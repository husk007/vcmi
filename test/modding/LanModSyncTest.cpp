/*
 * LanModSyncTest.cpp, part of VCMI engine
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 */

#include "StdInc.h"

#include <boost/dll/runtime_symbol_info.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <sstream>
#include <thread>

#if defined(__linux__)
#include <netinet/tcp.h>
#include <future>
#endif

#if !defined(VCMI_MOBILE) && !defined(_WIN32)
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "../../lib/network/NetworkConnection.h"
#include "../../lib/network/NetworkDiscoveryProtocol.h"
#include "../../lib/network/NetworkDiscovery.h"
#include "../../lib/modding/AtomicModSettings.h"
#include "../../lib/modding/LanModRecoveryJournal.h"
#include "../../lib/modding/LanRelaunchToken.h"
#include "../../lib/modding/LanRejoinTarget.h"
#include "../../lib/modding/LanRelaunchTokenFormat.h"
#include "../../clientapp/LanRelaunchProcess.h"
#include "../../lib/modding/ModArchiveDigest.h"
#include "../../lib/modding/LanModArchiveCache.h"
#include "../../lib/modding/LanModPackageStage.h"
#include "../../lib/modding/LanHostArchiveTransfer.h"
#include "../../lib/modding/LanHostModPublisher.h"
#include "../../lib/filesystem/MinizipExtensions.h"
#include "../../lib/filesystem/AdapterLoaders.h"
#include "../../lib/filesystem/CFilesystemLoader.h"

#include "../../lib/serializer/CMemorySerializer.h"
#include "../../lib/serializer/GameConnection.h"
#include "../../lib/networkPacks/PacksForLobby.h"
#include "../../lib/networkPacks/PacksForClient.h"
#include "../../lib/networkPacks/PacksForServer.h"
#include "../../lib/json/JsonNode.h"
#include "../../lib/modding/ModManager.h"
#include "../../lib/modding/ModVerificationInfo.h"
#include "../../lib/modding/CModHandler.h"
#include "../../lib/modding/ContentTypeHandler.h"
#include "../../lib/modding/ModDescription.h"
#include "../../lib/modding/ModScope.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/StartInfo.h"
#include "../../lib/mapping/CMapInfo.h"
#include "../../lib/mapping/CMap.h"
#include "../../lib/gameState/CGameState.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/VCMIDirs.h"
#include "../../lib/ScopeGuard.h"
#include "../../server/CVCMIServer.h"

TEST(LanModSyncTest, RealUdpDiscoveryKeepsLegacyReplyAndNegotiatesLanPreviewOnLoopback)
{
	struct HostAnnouncer final : IServerDiscoveryAnnouncer
	{
		bool inLobby = true;
		bool isInLobby() const override { return inLobby; }
		std::uint16_t getPort() const override { return 3031; }
	} host;

	NetworkContext context;
	using Udp = boost::asio::ip::udp;
	Udp::socket reservation(context, Udp::endpoint(Udp::v4(), 0));
	const auto discoveryPort = reservation.local_endpoint().port();
	reservation.close();
	auto listener = std::make_shared<ServerDiscoveryListener>(context, host, discoveryPort);
	listener->start();

	Udp::socket guest(context, Udp::endpoint(Udp::v4(), 0));
	const auto probe = [&](std::string_view query)
	{
		auto buffer = std::make_shared<std::array<char, 128>>();
		auto sender = std::make_shared<Udp::endpoint>();
		auto response = std::make_shared<std::string>();
		guest.async_receive_from(boost::asio::buffer(*buffer), *sender,
			[buffer, sender, response](const boost::system::error_code & error, std::size_t bytes)
			{
				if(!error)
					response->assign(buffer->data(), bytes);
			});

		const std::string message(query);
		guest.send_to(boost::asio::buffer(message),
			Udp::endpoint(boost::asio::ip::address_v4::loopback(), discoveryPort));
		context.run_for(std::chrono::milliseconds(250));
		if(response->empty())
		{
			guest.cancel();
			context.restart();
			context.poll();
		}
		context.restart();
		return *response;
	};

	const auto legacy = probe(LanModDiscovery::legacyProbe);
	ASSERT_EQ(legacy, "VCMI_SERVER:3031");
	const auto legacyReply = LanModDiscovery::parseReply(legacy);
	ASSERT_TRUE(legacyReply.has_value());
	EXPECT_FALSE(legacyReply->supportsModPreview);

	const auto upgraded = probe(LanModDiscovery::previewProbe);
	ASSERT_EQ(upgraded, "VCMI_SERVER:3031;lanModSync=preview");
	const auto upgradedReply = LanModDiscovery::parseReply(upgraded);
	ASSERT_TRUE(upgradedReply.has_value());
	EXPECT_TRUE(upgradedReply->supportsModPreview);

	host.inLobby = false;
	EXPECT_TRUE(probe(LanModDiscovery::previewProbe).empty());
	listener->stop();
}

TEST(LanModSyncTest, ReopeningDiscoveryReleasesOldGuestAndFindsCurrentHost)
{
	struct HostAnnouncer final : IServerDiscoveryAnnouncer
	{
		std::uint16_t port = 31317;
		bool isInLobby() const override { return true; }
		std::uint16_t getPort() const override { return port; }
	} host;

	NetworkContext context;
	using Udp = boost::asio::ip::udp;
	Udp::socket reservation(context, Udp::endpoint(Udp::v4(), 0));
	const auto discoveryPort = reservation.local_endpoint().port();
	reservation.close();
	auto listener = std::make_shared<ServerDiscoveryListener>(context, host, discoveryPort);
	listener->start();
	const Udp::endpoint destination(boost::asio::ip::address_v4::loopback(), discoveryPort);

	std::vector<DiscoveredServer> firstResults;
	auto first = std::make_shared<ServerDiscovery>(context,
		[&](const DiscoveredServer & server){ firstResults.push_back(server); }, destination);
	std::weak_ptr<ServerDiscovery> firstLifetime = first;
	first->start();
	context.run_for(std::chrono::milliseconds(300));
	ASSERT_TRUE(std::any_of(firstResults.begin(), firstResults.end(), [&](const auto & server)
	{
		return server.address == "127.0.0.1" && server.port == host.port && server.lanModSyncPreview;
	}));

	const auto firstCount = firstResults.size();
	first->abort();
	first.reset();
	host.port = 31318;

	std::vector<DiscoveredServer> secondResults;
	auto second = std::make_shared<ServerDiscovery>(context,
		[&](const DiscoveredServer & server){ secondResults.push_back(server); }, destination);
	std::weak_ptr<ServerDiscovery> secondLifetime = second;
	second->start();
	context.restart();
	context.run_for(std::chrono::milliseconds(300));
	EXPECT_TRUE(firstLifetime.expired()) << "Closed discovery retained its asynchronous handlers";
	EXPECT_EQ(firstResults.size(), firstCount) << "Closed discovery delivered a late host result";
	EXPECT_TRUE(std::any_of(secondResults.begin(), secondResults.end(), [&](const auto & server)
	{
		return server.address == "127.0.0.1" && server.port == host.port && server.lanModSyncPreview;
	}));
	EXPECT_TRUE(std::none_of(secondResults.begin(), secondResults.end(), [](const auto & server)
	{
		return server.port == 31317;
	}));

	second->abort();
	second.reset();
	listener->stop();
	context.restart();
	context.run_for(std::chrono::milliseconds(300));
	EXPECT_TRUE(secondLifetime.expired());
}

TEST(LanModSyncTest, DiscoveryExpiresBusyHostAndRediscoversItWithoutReopening)
{
	struct HostAnnouncer final : IServerDiscoveryAnnouncer
	{
		bool inLobby = true;
		bool isInLobby() const override { return inLobby; }
		std::uint16_t getPort() const override { return 31317; }
	} host;

	NetworkContext context;
	using Udp = boost::asio::ip::udp;
	Udp::socket reservation(context, Udp::endpoint(Udp::v4(), 0));
	const auto discoveryPort = reservation.local_endpoint().port();
	reservation.close();
	auto listener = std::make_shared<ServerDiscoveryListener>(context, host, discoveryPort);
	listener->start();
	std::vector<DiscoveredServer> results;
	auto guest = std::make_shared<ServerDiscovery>(context,
		[&](const DiscoveredServer & server){ results.push_back(server); },
		Udp::endpoint(boost::asio::ip::address_v4::loopback(), discoveryPort));
	const auto pump = [&](std::chrono::milliseconds duration)
	{
		context.restart();
		context.run_for(duration);
	};

	guest->start();
	pump(std::chrono::milliseconds(350));
	ASSERT_FALSE(results.empty());
	EXPECT_TRUE(results.back().available);
	EXPECT_TRUE(results.back().lanModSyncPreview);
	pump(std::chrono::milliseconds(2200));
	EXPECT_TRUE(std::none_of(results.begin(), results.end(), [](const auto & server){ return !server.available; }));

	// Playing hosts do not advertise an open lobby. The guest remains on
	// the same discovery screen while the host leaves and returns.
	host.inLobby = false;
	pump(std::chrono::milliseconds(5200));
	ASSERT_FALSE(results.empty());
	EXPECT_FALSE(results.back().available);
	EXPECT_EQ(results.back().port, host.getPort());
	EXPECT_EQ(std::count_if(results.begin(), results.end(), [](const auto & server){ return !server.available; }), 1);

	host.inLobby = true;
	pump(std::chrono::milliseconds(1500));
	ASSERT_FALSE(results.empty());
	EXPECT_TRUE(results.back().available);
	EXPECT_TRUE(results.back().lanModSyncPreview);
	EXPECT_EQ(results.back().port, host.getPort());

	guest->abort();
	listener->stop();
	pump(std::chrono::milliseconds(100));
}

TEST(LanModSyncTest, DirectIpJoinNegotiatesOptInPreviewAndFallsBackForLegacyHost)
{
	struct HostAnnouncer final : IServerDiscoveryAnnouncer
	{
		bool isInLobby() const override { return true; }
		std::uint16_t getPort() const override { return 31317; }
	} host;

	NetworkContext hostContext;
	using Udp = boost::asio::ip::udp;
	Udp::socket reservation(hostContext, Udp::endpoint(Udp::v4(), 0));
	const auto discoveryPort = reservation.local_endpoint().port();
	reservation.close();

	auto announcer = std::make_shared<ServerDiscoveryListener>(hostContext, host, discoveryPort);
	announcer->start();

	// The old discovery response does not authorize the new TCP packet.
	Udp::socket legacy(hostContext, Udp::endpoint(Udp::v4(), 0));
	const auto legacyPort = legacy.local_endpoint().port();
	std::array<char, 128> legacyBuffer{};
	Udp::endpoint legacySender;
	legacy.async_receive_from(boost::asio::buffer(legacyBuffer), legacySender,
		[&](const boost::system::error_code & error, std::size_t)
		{
			if(!error)
			{
				const std::string legacyReply = "VCMI_SERVER:31317";
				legacy.send_to(boost::asio::buffer(legacyReply), legacySender);
			}
		});

	std::thread hostThread([&]() { hostContext.run(); });
	const bool upgraded = ServerDiscovery::probeHostPreview("127.0.0.1", 31317, discoveryPort);
	const bool wrongGamePort = ServerDiscovery::probeHostPreview("127.0.0.1", 31318, discoveryPort);
	const bool legacyFallback = ServerDiscovery::probeHostPreview("127.0.0.1", 31317, legacyPort);

	boost::asio::post(hostContext, [announcer]() { announcer->stop(); });
	hostThread.join();

	// The same endpoint can become a legacy host while the guest restarts.
	// Re-probing must downgrade to LobbyQueryState rather than using stale capability.
	NetworkContext replacementContext;
	Udp::socket replacementHost(replacementContext, Udp::endpoint(Udp::v4(), discoveryPort));
	std::array<char, 128> replacementBuffer{};
	Udp::endpoint replacementSender;
	replacementHost.async_receive_from(boost::asio::buffer(replacementBuffer), replacementSender,
		[&](const boost::system::error_code & error, std::size_t)
		{
			if(!error)
			{
				const std::string legacyReply = "VCMI_SERVER:31317";
				replacementHost.send_to(boost::asio::buffer(legacyReply), replacementSender);
			}
		});
	std::thread replacementThread([&]() { replacementContext.run_for(std::chrono::milliseconds(900)); });
	const bool staleCapability = ServerDiscovery::probeHostPreview("127.0.0.1", 31317, discoveryPort);
	replacementThread.join();

	EXPECT_FALSE(staleCapability);
	EXPECT_TRUE(upgraded);
	EXPECT_FALSE(wrongGamePort);
	EXPECT_FALSE(legacyFallback);
}

TEST(LanModSyncTest, DirectIpPreviewIgnoresLegacyReplyBeforeOptInReply)
{
	NetworkContext hostContext;
	using Udp = boost::asio::ip::udp;
	Udp::socket host(hostContext, Udp::endpoint(Udp::v4(), 0));
	const auto discoveryPort = host.local_endpoint().port();
	std::array<char, 128> buffer{};
	Udp::endpoint guest;
	host.async_receive_from(boost::asio::buffer(buffer), guest,
		[&](const boost::system::error_code & error, std::size_t)
		{
			if(error)
				return;
			const auto legacy = LanModDiscovery::replyForProbe(LanModDiscovery::legacyProbe, 31317);
			const auto upgraded = LanModDiscovery::replyForProbe(LanModDiscovery::previewProbe, 31317);
			host.send_to(boost::asio::buffer(legacy), guest);
			host.send_to(boost::asio::buffer(upgraded), guest);
		});
	std::thread hostThread([&]() { hostContext.run(); });
	const bool supportsPreview = ServerDiscovery::probeHostPreview("127.0.0.1", 31317, discoveryPort);
	hostThread.join();
	EXPECT_TRUE(supportsPreview) << "Legacy UDP reply suppressed the later opt-in LAN preview";
}

TEST(LanModSyncTest, DirectIpPreviewRetriesLostFirstProbe)
{
	NetworkContext hostContext;
	using Udp = boost::asio::ip::udp;
	Udp::socket host(hostContext, Udp::endpoint(Udp::v4(), 0));
	const auto discoveryPort = host.local_endpoint().port();
	std::array<char, 128> buffer{};
	Udp::endpoint guest;
	unsigned probes = 0;
	std::function<void()> receiveNext;
	receiveNext = [&]()
	{
		host.async_receive_from(boost::asio::buffer(buffer), guest,
			[&](const boost::system::error_code & error, std::size_t size)
			{
				if(error)
					return;
				if(std::string_view(buffer.data(), size) != LanModDiscovery::previewProbe)
					return;
				if(++probes == 1)
				{
					// Simulate a lost response to the first direct-IP discovery request.
					receiveNext();
					return;
				}
				const auto response = LanModDiscovery::replyForProbe(LanModDiscovery::previewProbe, 31317);
				host.send_to(boost::asio::buffer(response), guest);
			});
	};
	receiveNext();
	std::thread hostThread([&]() { hostContext.run_for(std::chrono::seconds(1)); });
	const bool supportsPreview = ServerDiscovery::probeHostPreview("127.0.0.1", 31317, discoveryPort);
	hostThread.join();
	EXPECT_EQ(probes, 2u);
	EXPECT_TRUE(supportsPreview);
}

TEST(LanModSyncTest, ProductionHostAdvertisesAssignedPortAndResumesDiscoveryOnReturnToLobby)
{
	// The production server uses the fixed discovery port. A locally running
	// game can own it; CI isolates its independent host in another namespace.
	NetworkContext reservationContext;
	using Udp = boost::asio::ip::udp;
	Udp::socket reservation(reservationContext);
	reservation.open(Udp::v4());
	boost::system::error_code error;
	reservation.bind(Udp::endpoint(Udp::v4(), 3030), error);
	if(error == boost::asio::error::address_in_use)
		GTEST_SKIP() << "UDP discovery port is already in use";
	ASSERT_FALSE(error) << error.message();
	reservation.close();

	// A local-only game with a configured port must not take the LAN discovery
	// socket, even when it returns from gameplay to its own lobby.
	struct TimeoutProbe final : INetworkConnection
	{
		std::optional<std::chrono::milliseconds> timeout;
		bool includesHeartbeats = false;
		unsigned timeoutUpdates = 0;
		void sendPacket(const std::vector<std::byte> &) override {}
		void setAsyncWritesEnabled(bool) override {}
		void close() override {}
		void setReceiveTimeout(std::chrono::milliseconds value, bool includeHeartbeats) override
		{
			timeout = value;
			includesHeartbeats = includeHeartbeats;
			++timeoutUpdates;
		}
	};

	CVCMIServer localGame(3030, true);
	ASSERT_EQ(localGame.prepare(false, false), 0);
	auto localConnection = std::make_shared<TimeoutProbe>();
	localGame.onNewConnection(localConnection);
	EXPECT_FALSE(localConnection->timeout.has_value());
	localGame.activeConnections.back()->connectionID = GameConnectionID::FIRST_CONNECTION;
	localGame.setState(EServerState::GAMEPLAY);
	localGame.setState(EServerState::LOBBY);
	EXPECT_EQ(localConnection->timeoutUpdates, 0u);
	localGame.activeConnections.clear();
	reservation.open(Udp::v4());
	reservation.bind(Udp::endpoint(Udp::v4(), 3030), error);
	ASSERT_FALSE(error) << "Local-only game reserved LAN discovery: " << error.message();
	reservation.close();

	CVCMIServer server(0, false);
	const auto assignedPort = server.prepare(false, true);
	ASSERT_NE(assignedPort, 0);
	EXPECT_EQ(server.getPort(), assignedPort);

	// Exercise the actual host admission path. The real TCP inactivity/heartbeat
	// behavior is covered by SilentTcpHostTriggersOptInGuestDisconnectButHeartbeatKeepsGuestConnected.
	auto lanConnection = std::make_shared<TimeoutProbe>();
	server.onNewConnection(lanConnection);
	ASSERT_TRUE(lanConnection->timeout.has_value());
	EXPECT_EQ(*lanConnection->timeout, std::chrono::minutes(3));
	EXPECT_TRUE(lanConnection->includesHeartbeats);
	server.activeConnections.back()->connectionID = GameConnectionID::FIRST_CONNECTION;
	auto previewConnection = std::make_shared<TimeoutProbe>();
	server.onNewConnection(previewConnection);
	ASSERT_EQ(lanConnection->timeoutUpdates, 1u);
	ASSERT_EQ(previewConnection->timeoutUpdates, 1u);
	// Local game initialization must not consume the registered peer's idle budget.
	server.setState(EServerState::GAMEPLAY);
	EXPECT_EQ(lanConnection->timeoutUpdates, 2u);
	EXPECT_EQ(*lanConnection->timeout, std::chrono::minutes(3));
	EXPECT_TRUE(lanConnection->includesHeartbeats);
	server.setState(EServerState::GAMEPLAY);
	EXPECT_EQ(lanConnection->timeoutUpdates, 2u);
	server.setState(EServerState::LOBBY);
	EXPECT_EQ(lanConnection->timeoutUpdates, 3u);
	EXPECT_EQ(previewConnection->timeoutUpdates, 1u);
	server.activeConnections.clear();

	auto & context = server.getNetworkHandler().getContext();
	const auto probe = [&]()
	{
		context.restart();
		std::thread networkThread([&]() { context.run_for(std::chrono::milliseconds(600)); });
		const bool supported = ServerDiscovery::probeHostPreview("127.0.0.1", assignedPort);
		networkThread.join();
		return supported;
	};

	EXPECT_TRUE(probe()) << "Direct join must negotiate the actual listening TCP port";
	server.setState(EServerState::GAMEPLAY);
	EXPECT_FALSE(probe()) << "An active game must not advertise an open lobby";
	server.setState(EServerState::LOBBY);
	EXPECT_TRUE(probe()) << "A reopened lobby must advertise mod sync again";

	// The first host owns UDP 3030. The second must still negotiate mod sync
	// at its assigned game port, and must not inherit the first host's reply.
	CVCMIServer secondServer(0, false);
	const auto secondPort = secondServer.prepare(false, true);
	ASSERT_NE(secondPort, 0);
	ASSERT_NE(secondPort, assignedPort);
	ASSERT_NE(secondPort, 3030);
	auto & secondContext = secondServer.getNetworkHandler().getContext();
	const auto probeSecond = [&]()
	{
		context.restart();
		secondContext.restart();
		std::thread firstThread([&]() { context.run_for(std::chrono::milliseconds(600)); });
		std::thread secondThread([&]() { secondContext.run_for(std::chrono::milliseconds(600)); });
		const bool supported = ServerDiscovery::probeHostPreview("127.0.0.1", secondPort);
		firstThread.join();
		secondThread.join();
		return supported;
	};
	EXPECT_TRUE(probeSecond()) << "A second host must negotiate without the broadcast port";
	secondServer.setState(EServerState::GAMEPLAY);
	EXPECT_FALSE(probeSecond()) << "The first host must not authorize preview of the second host";
	secondServer.setState(EServerState::LOBBY);
	EXPECT_TRUE(probeSecond()) << "The second host must reopen its direct discovery socket";

	// The optional UDP game port may be occupied even though the TCP port is free.
	// The first host must continue negotiating through the original discovery port.
	server.setState(EServerState::GAMEPLAY);
	reservation.open(Udp::v4());
	reservation.bind(Udp::endpoint(Udp::v4(), assignedPort), error);
	ASSERT_FALSE(error) << error.message();
	server.setState(EServerState::LOBBY);
	EXPECT_TRUE(probe()) << "An unavailable direct UDP port must not disable broadcast negotiation";
	reservation.close();
}

TEST(LanModSyncTest, LanTcpOptInPreviewRoundTripsHostModListWithoutAlteringLegacyPackets)
{
	LobbyQueryState legacyQuery;
	LobbyQueryModSync optInQuery;
	const auto legacyQueryCopy = CMemorySerializer::deepCopy<CPack>(legacyQuery);
	const auto optInQueryCopy = CMemorySerializer::deepCopy<CPack>(optInQuery);
	ASSERT_NE(legacyQueryCopy, nullptr);
	ASSERT_NE(optInQueryCopy, nullptr);
	EXPECT_EQ(dynamic_cast<LobbyQueryModSync *>(legacyQueryCopy.get()), nullptr);
	EXPECT_NE(dynamic_cast<LobbyQueryModSync *>(optInQueryCopy.get()), nullptr);

	ModVerificationInfo mod;
	mod.name = "Host Mod";
	mod.version = CModVersion(1, 2, 3);

	LobbyModsCheck legacyResponse;
	legacyResponse.vcmiVersion = "test-version";
	legacyResponse.hostAccountDisplayName = "Host";
	legacyResponse.participantNames = {"Host", "Guest"};
	legacyResponse.mods.emplace("hostmod", mod);

	LobbyModSyncPreview optInResponse;
	static_cast<LobbyModsCheck &>(optInResponse) = legacyResponse;
	optInResponse.acceptingPlayers = false;
	optInResponse.humanPlayerSlots = 3;
	optInResponse.archives.emplace("hostmod", ModArchiveManifestEntry{std::string(64, 'a'), 42});
	// The 2 GiB archive limit must also survive VCMI signed-varint serialization.
	optInResponse.archives.emplace("largehostmod", ModArchiveManifestEntry{std::string(64, 'b'), static_cast<std::int64_t>(LanModArchiveCache::maxArchiveBytes)});

	const auto legacyResponseCopy = CMemorySerializer::deepCopy<CPack>(legacyResponse);
	const auto optInResponseCopy = CMemorySerializer::deepCopy<CPack>(optInResponse);
	ASSERT_NE(legacyResponseCopy, nullptr);
	ASSERT_NE(optInResponseCopy, nullptr);
	EXPECT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacyResponseCopy.get()), nullptr);
	const auto * decoded = dynamic_cast<LobbyModSyncPreview *>(optInResponseCopy.get());
	ASSERT_NE(decoded, nullptr);
	EXPECT_EQ(decoded->vcmiVersion, legacyResponse.vcmiVersion);
	EXPECT_EQ(decoded->hostAccountDisplayName, "Host");
	EXPECT_EQ(decoded->participantNames, legacyResponse.participantNames);
	EXPECT_FALSE(decoded->acceptingPlayers);
	EXPECT_EQ(decoded->humanPlayerSlots, 3U);
	ASSERT_EQ(decoded->mods.size(), 1);
	EXPECT_EQ(decoded->mods.at("hostmod").name, mod.name);
	EXPECT_EQ(decoded->mods.at("hostmod").version, mod.version);
	ASSERT_EQ(decoded->archives.size(), 2);
	EXPECT_EQ(decoded->archives.at("hostmod").sha256, std::string(64, 'a'));
	EXPECT_EQ(decoded->archives.at("hostmod").bytes, 42);
	EXPECT_EQ(decoded->archives.at("largehostmod").sha256, std::string(64, 'b'));
	EXPECT_EQ(decoded->archives.at("largehostmod").bytes, static_cast<std::int64_t>(LanModArchiveCache::maxArchiveBytes));
}

TEST(LanModSyncTest, FailedTcpWriteNotifiesGuestOfLostConnection)
{
	NetworkContext context;
	const auto loopback = boost::asio::ip::address_v4::loopback();
	NetworkAcceptor acceptor(context, {loopback, 0});
	auto socket = std::make_shared<NetworkSocket>(context);
	socket->connect(acceptor.local_endpoint());
	NetworkSocket hostSocket(context);
	acceptor.accept(hostSocket);

	struct Guest final : INetworkConnectionListener
	{
		std::string error;
		int disconnects = 0;
		std::vector<std::byte> received;
		void onDisconnected(const NetworkConnectionPtr &, const std::string & reason) override
		{
			error = reason;
			++disconnects;
		}
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & bytes) override { received = bytes; }
	} guest;

	auto connection = std::make_shared<NetworkConnection>(guest, socket, context);
	connection->start();
	// Model a failed outgoing TCP path while the host still has an open socket.
	// No incoming EOF can trigger cleanup unless sendPacket closes the connection.
	socket->shutdown(boost::asio::ip::tcp::socket::shutdown_send);
	connection->sendPacket({std::byte{1}});
	EXPECT_TRUE(guest.error.empty()) << "Disconnect callbacks must not run inside sendPacket";
	context.run_for(std::chrono::milliseconds(500));
	EXPECT_FALSE(guest.error.empty()) << "A failed outgoing packet left the LAN guest waiting indefinitely";
	EXPECT_FALSE(socket->is_open());
	connection->close();
	context.restart();
	context.poll();
	EXPECT_EQ(guest.disconnects, 1);

	// Reconnect to the same listening endpoint and negotiate a new lobby preview.
	Guest retryGuest;
	Guest retryHost;
	auto retrySocket = std::make_shared<NetworkSocket>(context);
	retrySocket->connect(acceptor.local_endpoint());
	auto retryHostSocket = std::make_shared<NetworkSocket>(context);
	acceptor.accept(*retryHostSocket);
	auto retryConnection = std::make_shared<NetworkConnection>(retryGuest, retrySocket, context);
	auto hostConnection = std::make_shared<NetworkConnection>(retryHost, retryHostSocket, context);
	GameConnection guestPeer(retryConnection);
	GameConnection hostPeer(hostConnection);
	retryConnection->start();
	hostConnection->start();

	LobbyQueryModSync query;
	guestPeer.sendPack(query);
	context.restart();
	context.run_for(std::chrono::milliseconds(500));
	const auto request = retryHost.received.empty() ? nullptr : hostPeer.retrievePack(retryHost.received);
	EXPECT_NE(dynamic_cast<LobbyQueryModSync *>(request.get()), nullptr);

	LobbyModSyncPreview preview;
	preview.vcmiVersion = VCMI_VERSION_STRING;
	preview.hostAccountDisplayName = "Retry host";
	ModVerificationInfo mod;
	mod.name = "Retry gameplay mod";
	mod.version = CModVersion(1, 2, 3);
	preview.mods.emplace("retrymod", mod);
	preview.archives.emplace("retrymod", ModArchiveManifestEntry{std::string(64, 'a'), 3});
	hostPeer.sendPack(preview);
	context.restart();
	context.run_for(std::chrono::milliseconds(500));
	const auto response = retryGuest.received.empty() ? nullptr : guestPeer.retrievePack(retryGuest.received);
	const auto * decoded = dynamic_cast<LobbyModSyncPreview *>(response.get());
	EXPECT_NE(decoded, nullptr);
	if(decoded)
	{
		EXPECT_EQ(decoded->hostAccountDisplayName, "Retry host");
		EXPECT_EQ(decoded->mods.count("retrymod"), 1);
		EXPECT_EQ(decoded->archives.count("retrymod"), 1);
		if(decoded->archives.count("retrymod"))
			EXPECT_EQ(decoded->archives.at("retrymod").sha256, std::string(64, 'a'));
	}
	EXPECT_TRUE(retryGuest.error.empty());
	EXPECT_TRUE(retryHost.error.empty());

	retryConnection->close();
	hostConnection->close();
	context.restart();
	context.poll();
}

#if defined(__linux__) && defined(TCP_USER_TIMEOUT)
TEST(LanModSyncTest, StalledTcpWriteReleasesLanGuestWithoutRunningHeartbeat)
{
	NetworkContext context;
	const auto loopback = boost::asio::ip::address_v4::loopback();
	NetworkAcceptor acceptor(context, {loopback, 0});
	auto socket = std::make_shared<NetworkSocket>(context);
	socket->connect(acceptor.local_endpoint());
	NetworkSocket hostSocket(context);
	acceptor.accept(hostSocket);
	hostSocket.set_option(boost::asio::socket_base::receive_buffer_size{4096});

	struct Guest final : INetworkConnectionListener
	{
		int disconnects = 0;
		void onDisconnected(const NetworkConnectionPtr &, const std::string &) override { ++disconnects; }
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> &) override {}
	} guest;

	auto connection = std::make_shared<NetworkConnection>(guest, socket, context);
	socket->set_option(boost::asio::socket_base::send_buffer_size{4096});
	const auto expectKernelTimeout = [&](int expected)
	{
		int value = -1;
		socklen_t size = sizeof(value);
		EXPECT_EQ(::getsockopt(socket->native_handle(), IPPROTO_TCP, TCP_USER_TIMEOUT, &value, &size), 0);
		EXPECT_EQ(value, expected);
	};
	expectKernelTimeout(0);
	connection->setReceiveTimeout(std::chrono::seconds(1));
	expectKernelTimeout(1000);
	connection->setReceiveTimeout(std::chrono::milliseconds::zero());
	expectKernelTimeout(0);
	connection->setReceiveTimeout(std::chrono::seconds(1));
	connection->start();

	// The peer never reads. The network context is not running, so only the
	// kernel deadline can release the blocked synchronous packet write.
	auto sending = std::async(std::launch::async, [&]()
	{
		connection->sendPacket(std::vector<std::byte>(16 * 1024 * 1024, std::byte{1}));
	});
	const auto result = sending.wait_for(std::chrono::seconds(8));
	if(result != std::future_status::ready)
	{
		boost::system::error_code ec;
		hostSocket.set_option(boost::asio::socket_base::linger(true, 0), ec);
		hostSocket.close(ec);
	}
	sending.get();
	EXPECT_EQ(result, std::future_status::ready);
	EXPECT_FALSE(socket->is_open());
	EXPECT_EQ(guest.disconnects, 0);
	context.run_for(std::chrono::milliseconds(500));
	EXPECT_EQ(guest.disconnects, 1);
}
#endif

TEST(LanModSyncTest, SilentTcpHostTriggersOptInGuestDisconnectButHeartbeatKeepsGuestConnected)
{
	NetworkContext context;
	const auto loopback = boost::asio::ip::address_v4::loopback();
	NetworkAcceptor acceptor(context, {loopback, 0});

	struct Guest final : INetworkConnectionListener
	{
		int disconnects = 0;
		bool waitingForRegistration = false;
		bool registrationReceived = false;
		std::vector<std::byte> received;
		std::vector<std::vector<std::byte>> receivedPackets;
		void onDisconnected(const NetworkConnectionPtr &, const std::string &) override { ++disconnects; }
		void onPacketReceived(const NetworkConnectionPtr & connection, const std::vector<std::byte> & bytes) override
		{
			received = bytes;
			receivedPackets.push_back(bytes);
			if(waitingForRegistration)
			{
				waitingForRegistration = false;
				registrationReceived = true;
				connection->setReceiveTimeout(std::chrono::seconds(6), true);
			}
		}
	} silentGuest, activeGuest, legacyGuest, stalledArchiveGuest, activeArchiveGuest, startingGuest, startingHost;

	NetworkSocket silentHost(context);
	NetworkSocket activeHost(context);
	NetworkSocket legacyHost(context);
	NetworkSocket stalledArchiveHost(context);
	NetworkSocket activeArchiveHost(context);
	const auto connectGuest = [&](Guest & guest, NetworkSocket & host)
	{
		auto socket = std::make_shared<NetworkSocket>(context);
		socket->connect(acceptor.local_endpoint());
		acceptor.accept(host);
		auto connection = std::make_shared<NetworkConnection>(guest, socket, context);
		connection->start();
		return connection;
	};

	auto silent = connectGuest(silentGuest, silentHost);
	auto active = connectGuest(activeGuest, activeHost);
	auto legacy = connectGuest(legacyGuest, legacyHost);
	auto stalledArchive = connectGuest(stalledArchiveGuest, stalledArchiveHost);
	auto activeArchive = connectGuest(activeArchiveGuest, activeArchiveHost);
	auto startingHostSocket = std::make_shared<NetworkSocket>(context);
	auto starting = connectGuest(startingGuest, *startingHostSocket);
	auto startingHostConnection = std::make_shared<NetworkConnection>(startingHost, startingHostSocket, context);
	starting->setReceiveTimeout(std::chrono::seconds(6));
	silent->setReceiveTimeout(std::chrono::seconds(6));
	activeGuest.waitingForRegistration = true;
	active->setReceiveTimeout(std::chrono::seconds(6), false);
	// Receiving the registration payload changes the guest to the idle lobby policy.
	const uint32_t registration[] = {sizeof(uint32_t), 1};
	boost::system::error_code registrationError;
	boost::asio::write(activeHost, boost::asio::buffer(registration), registrationError);
	ASSERT_FALSE(registrationError);
	stalledArchive->setReceiveTimeout(std::chrono::seconds(6), false);
	activeArchive->setReceiveTimeout(std::chrono::seconds(6), false);

	// The production heartbeat runs every 10 seconds. An incoming heartbeat
	// shortly before its first tick must renew the receive activity timestamp.
	NetworkTimer hostHeartbeat(context);
	hostHeartbeat.expires_after(std::chrono::seconds(7));
	bool heartbeatSent = false;
	bool archiveHeartbeatSent = false;
	bool archivePayloadSent = false;
	hostHeartbeat.async_wait([&](const boost::system::error_code & ec)
	{
		if(ec)
			return;
		const uint32_t heartbeat = 0;
		boost::system::error_code writeError;
		boost::asio::write(activeHost, boost::asio::buffer(&heartbeat, sizeof(heartbeat)), writeError);
		heartbeatSent = !writeError;
		boost::asio::write(stalledArchiveHost, boost::asio::buffer(&heartbeat, sizeof(heartbeat)), writeError);
		archiveHeartbeatSent = !writeError;
		const uint32_t payload[] = {sizeof(uint32_t), 42};
		boost::asio::write(activeArchiveHost, boost::asio::buffer(payload), writeError);
		archivePayloadSent = !writeError;

		// Simulate a registered peer finishing local game initialization after
		// its old deadline expired. The host has not sent any packet yet.
		starting->setReceiveTimeout(std::chrono::seconds(6));
		startingHostConnection->start();
	});

	// Exchange gameplay-shaped payloads after the original heartbeat deadline.
	// The host's own first heartbeat is not due until 17 seconds, so it cannot
	// accidentally keep the guest alive before its first timeout check.
	const std::vector<std::vector<std::byte>> guestPackets{
		{std::byte{43}}, {std::byte{45}, std::byte{46}}, {std::byte{47}}};
	const std::vector<std::vector<std::byte>> hostPackets{
		{std::byte{44}}, std::vector<std::byte>(64 * 1024, std::byte{48}), {std::byte{49}}};
	NetworkTimer gameplay(context);
	gameplay.expires_after(std::chrono::milliseconds(10500));
	gameplay.async_wait([&](const boost::system::error_code & ec)
	{
		if(ec || startingGuest.disconnects || startingHost.disconnects)
			return;
		// A started match can send several gameplay updates before the peer reads again.
		// Check ordering and framing of the whole burst, including a larger payload.
		for(const auto & packet : guestPackets)
			starting->sendPacket(packet);
		for(const auto & packet : hostPackets)
			startingHostConnection->sendPacket(packet);
	});

	context.run_for(std::chrono::seconds(11));
	EXPECT_TRUE(heartbeatSent);
	EXPECT_TRUE(archiveHeartbeatSent);
	EXPECT_TRUE(archivePayloadSent);
	EXPECT_EQ(stalledArchiveGuest.disconnects, 1) << "Heartbeat-only socket must not stall a pending preview, registration or download indefinitely";
	EXPECT_EQ(activeArchiveGuest.disconnects, 0) << "An actual archive response must renew the payload deadline";
	EXPECT_EQ(silentGuest.disconnects, 1) << "Silent host must reach the guest's disconnect/rollback path";
	EXPECT_TRUE(activeGuest.registrationReceived);
	EXPECT_EQ(activeGuest.disconnects, 0) << "A registered lobby guest must survive idle heartbeats";
	EXPECT_EQ(legacyGuest.disconnects, 0) << "Default TCP behavior must remain unchanged";
	EXPECT_EQ(startingGuest.disconnects, 0) << "Local initialization must not consume the renewed peer deadline";
	EXPECT_EQ(startingHost.disconnects, 0);
	EXPECT_EQ(startingGuest.receivedPackets, hostPackets);
	EXPECT_EQ(startingHost.receivedPackets, guestPackets);

	silent->close();
	active->close();
	legacy->close();
	stalledArchive->close();
	activeArchive->close();
	starting->close();
	startingHostConnection->close();
	context.restart();
	context.poll();
	EXPECT_EQ(silentGuest.disconnects, 1);
	EXPECT_EQ(stalledArchiveGuest.disconnects, 1);
}

TEST(LanModSyncTest, RealTcpLobbyPreviewTransportsLegacyAndOptInPacketsOnLoopback)
{
	// Keep the io_context alive until both TCP peers and their sockets are destroyed.
	auto network = INetworkHandler::createHandler();
	struct Host final : INetworkServerListener
	{
		std::map<NetworkConnectionPtr, std::unique_ptr<GameConnection>> connections;
		int legacyQueries = 0;
		int optInQueries = 0;
		bool acceptingPlayers = true;

		void onNewConnection(const NetworkConnectionPtr & connection) override
		{
			connections.emplace(connection, std::make_unique<GameConnection>(connection));
		}

		void onDisconnected(const NetworkConnectionPtr & connection, const std::string &) override
		{
			connections.erase(connection);
		}

		void onPacketReceived(const NetworkConnectionPtr & connection, const std::vector<std::byte> & bytes) override
		{
			auto & peer = *connections.at(connection);
			const auto query = peer.retrievePack(bytes);
			LobbyModsCheck response;
			response.vcmiVersion = VCMI_VERSION_STRING;
			response.hostAccountDisplayName = "LAN host";
			response.participantNames = {"LAN host"};
			ModVerificationInfo mod;
			mod.name = "Host gameplay mod";
			mod.version = CModVersion(1, 2, 3);
			response.mods.emplace("hostmod", mod);

			if(dynamic_cast<LobbyQueryModSync *>(query.get()))
			{
				++optInQueries;
				LobbyModSyncPreview extended;
				static_cast<LobbyModsCheck &>(extended) = response;
				extended.acceptingPlayers = acceptingPlayers;
				extended.archives.emplace("hostmod", ModArchiveManifestEntry{std::string(64, 'a'), 3});
				peer.sendPack(extended);
			}
			else if(dynamic_cast<LobbyQueryState *>(query.get()))
			{
				++legacyQueries;
				peer.sendPack(response);
			}
		}
	} host;

	struct Guest final : INetworkClientListener
	{
		bool optIn = false;
		int failedAttempts = 0;
		std::function<void()> retryAfterFailure;
		std::string failure;
		NetworkConnectionPtr connection;
		std::unique_ptr<GameConnection> peer;
		std::unique_ptr<CPack> response;

		explicit Guest(bool upgraded) : optIn(upgraded) {}

		void onConnectionFailed(const std::string & error) override
		{
			++failedAttempts;
			failure = error;
			if(failedAttempts == 1 && retryAfterFailure)
				retryAfterFailure();
		}
		void onConnectionEstablished(const NetworkConnectionPtr & connected) override
		{
			connection = connected;
			peer = std::make_unique<GameConnection>(connection);
			if(optIn)
			{
				LobbyQueryModSync query;
				peer->sendPack(query);
			}
			else
			{
				LobbyQueryState query;
				peer->sendPack(query);
			}
		}
		void onDisconnected(const NetworkConnectionPtr &, const std::string & error) override { failure = error; }
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & bytes) override
		{
			response = peer->retrievePack(bytes);
		}
	} legacy(false), upgraded(true);

	// Use VCMI's actual framed TCP transport and GameConnection packet serializer.
	auto server = network->createServerTCP(host);
	const auto port = server->start(0);
	ASSERT_NE(port, 0);
	// Retry from the timeout callback without waiting for cancelled I/O to drain.
	upgraded.retryAfterFailure = [&]()
	{
		EXPECT_EQ(upgraded.failure, "TCP connection timed out");
		EXPECT_FALSE(upgraded.connection);
		EXPECT_EQ(host.optInQueries, 0);
		upgraded.failure.clear();
		network->connectToRemote(upgraded, "127.0.0.1", port, std::chrono::seconds(5));
	};
	network->connectToRemote(upgraded, "127.0.0.1", port, std::chrono::milliseconds(30));
	ASSERT_EQ(network->getContext().poll_one(), 1);
	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	network->connectToRemote(legacy, "127.0.0.1", port);
	network->getContext().run_for(std::chrono::milliseconds(1600));

	EXPECT_TRUE(legacy.failure.empty()) << legacy.failure;
	EXPECT_TRUE(upgraded.failure.empty()) << upgraded.failure;
	EXPECT_EQ(upgraded.failedAttempts, 1);
	EXPECT_EQ(host.legacyQueries, 1);
	EXPECT_EQ(host.optInQueries, 1);
	const auto * legacyPreview = dynamic_cast<LobbyModsCheck *>(legacy.response.get());
	const auto * optInPreview = dynamic_cast<LobbyModSyncPreview *>(upgraded.response.get());
	ASSERT_NE(legacyPreview, nullptr);
	EXPECT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacy.response.get()), nullptr);
	ASSERT_NE(optInPreview, nullptr);
	EXPECT_EQ(legacyPreview->mods.size(), 1);
	EXPECT_EQ(legacyPreview->mods.at("hostmod").version, CModVersion(1, 2, 3));
	EXPECT_EQ(optInPreview->hostAccountDisplayName, "LAN host");
	EXPECT_EQ(optInPreview->hostAccountDisplayName, legacyPreview->hostAccountDisplayName);
	EXPECT_EQ(optInPreview->participantNames, legacyPreview->participantNames);
	const LanRejoinTarget selectedHost{"127.0.0.1", port, true};
	EXPECT_EQ(selectedHost.displayEndpoint(), "127.0.0.1:" + std::to_string(port));
	EXPECT_EQ((LanRejoinTarget{"::1", port, true}).displayEndpoint(), "[::1]:" + std::to_string(port));
	EXPECT_EQ(optInPreview->mods.size(), legacyPreview->mods.size());
	EXPECT_EQ(optInPreview->mods.at("hostmod").name, legacyPreview->mods.at("hostmod").name);
	EXPECT_EQ(optInPreview->mods.at("hostmod").version, legacyPreview->mods.at("hostmod").version);
	ASSERT_EQ(optInPreview->archives.size(), 1);
	EXPECT_EQ(optInPreview->archives.at("hostmod").bytes, 3);
	EXPECT_EQ(optInPreview->archives.at("hostmod").sha256, std::string(64, 'a'));
	EXPECT_TRUE(optInPreview->acceptingPlayers);

	// Exercise the guest's recoverable installed-only preset with mods received over actual TCP.
	JsonNode guestPreset;
	guestPreset["activePreset"].String() = "personal";
	guestPreset["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	guestPreset["presets"]["personal"]["mods"].Vector().emplace_back("personalmod");
	guestPreset["presets"]["personal"]["settings"]["personalmod"]["units"].Bool() = true;
	guestPreset["presets"]["personal"]["settings"]["hostmod"]["variants"].Bool() = false;
	const auto originalPreset = guestPreset.toCompactString();

	ModListVerificationStatus guestStatuses;
	for(const auto & hostMod : optInPreview->mods)
		guestStatuses.emplace(hostMod.first, ModVerificationStatus::DISABLED);
	guestStatuses.emplace("personalmod", ModVerificationStatus::EXCESSIVE);
	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(guestStatuses);
	ASSERT_TRUE(plan.has_value());
	EXPECT_TRUE(plan->downloadOrUpdate.empty());

	LanModSessionState::begin(guestPreset);
	LanModSessionState::applyInstalledOnlyPlan(guestPreset, *plan);
	LanModSessionState::setRejoinTarget(guestPreset, {"127.0.0.1", port, true, {"Guest Alice"}, false});
	const std::string relaunchToken(64, 'c');
	LanModSessionState::prepareControlledRelaunch(guestPreset, relaunchToken);
	ASSERT_EQ(LanModSessionState::recoverOnStartup(guestPreset, relaunchToken), LanSessionStartupAction::RESUMED);

	const auto rejoin = LanModSessionState::getRejoinTarget(guestPreset);
	ASSERT_TRUE(rejoin.has_value());
	EXPECT_EQ(rejoin->hostname, "127.0.0.1");
	EXPECT_EQ(rejoin->port, port);
	EXPECT_TRUE(rejoin->previewCapability);
	EXPECT_EQ(rejoin->playerNames, std::vector<std::string>({"Guest Alice"}));
	EXPECT_FALSE(rejoin->loadGame);
	const auto & staged = guestPreset["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector();
	EXPECT_NE(std::find(staged.begin(), staged.end(), JsonNode("hostmod")), staged.end());
	EXPECT_EQ(std::find(staged.begin(), staged.end(), JsonNode("personalmod")), staged.end());
	EXPECT_TRUE(plan->matchesResolvedHostMods(optInPreview->mods, {"vcmi", "hostmod"}));

	// The restarted client must establish a second real TCP connection to the saved host.
	// Closing the original query connection also exercises the host's disconnect path.
	upgraded.connection->close();
	// A host that starts gameplay while the guest relaunches must refuse a fresh join.
	host.acceptingPlayers = false;
	Guest resumedGuest(true);
	network->getContext().restart();
	network->connectToRemote(resumedGuest, rejoin->hostname, rejoin->port, std::chrono::seconds(5));
	network->getContext().run_for(std::chrono::milliseconds(1500));

	EXPECT_TRUE(resumedGuest.failure.empty()) << resumedGuest.failure;
	EXPECT_EQ(host.optInQueries, 2);
	const auto * freshPreview = dynamic_cast<LobbyModSyncPreview *>(resumedGuest.response.get());
	ASSERT_NE(freshPreview, nullptr);
	ASSERT_EQ(freshPreview->mods.size(), 1);
	EXPECT_EQ(freshPreview->mods.at("hostmod").version, CModVersion(1, 2, 3));
	ASSERT_EQ(freshPreview->archives.size(), 1);
	EXPECT_EQ(freshPreview->archives.at("hostmod").sha256, optInPreview->archives.at("hostmod").sha256);
	EXPECT_FALSE(freshPreview->acceptingPlayers);
	EXPECT_TRUE(plan->matchesResolvedHostMods(freshPreview->mods, {"vcmi", "hostmod"}));

	EXPECT_TRUE(LanModSessionState::restore(guestPreset));
	EXPECT_EQ(guestPreset.toCompactString(), originalPreset);
	RecordProperty("boundedConnectImmediateRetry", "passed");

	// A player cancelling the connecting screen must not wait for the TCP deadline.
	// Retry from the cancellation callback and receive the real host manifest.
	Guest cancelled(true);
	host.acceptingPlayers = true;
	cancelled.retryAfterFailure = [&]()
	{
		EXPECT_EQ(cancelled.failure, "TCP connection cancelled");
		EXPECT_FALSE(cancelled.connection);
		EXPECT_EQ(host.optInQueries, 2);
		cancelled.failure.clear();
		network->connectToRemote(cancelled, "127.0.0.1", port, std::chrono::seconds(5));
	};
	network->getContext().restart();
	network->connectToRemote(cancelled, "127.0.0.1", port, std::chrono::seconds(30));
	network->cancelRemoteConnect(cancelled);
	network->getContext().run_for(std::chrono::milliseconds(1500));
	EXPECT_EQ(cancelled.failedAttempts, 1);
	EXPECT_TRUE(cancelled.failure.empty()) << cancelled.failure;
	EXPECT_EQ(host.optInQueries, 3);
	const auto * afterCancel = dynamic_cast<LobbyModSyncPreview *>(cancelled.response.get());
	ASSERT_NE(afterCancel, nullptr);
	EXPECT_TRUE(afterCancel->acceptingPlayers);
	EXPECT_EQ(afterCancel->archives.at("hostmod").sha256, optInPreview->archives.at("hostmod").sha256);
	RecordProperty("cancelledConnectImmediateRetry", "passed");

	network->stop();
}


TEST(LanModSyncTest, VerifiedCachedZipStagesSideBySideWithoutTouchingPrivateMod)
{
	namespace fs = std::filesystem;
	const fs::path base = fs::temp_directory_path() / ("vcmi-lan-stage-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(base));
	const auto cleanup = vstd::makeScopeGuard([&](){ std::error_code ec; fs::remove_all(base, ec); });
	const auto privateDefinition = base / "guest" / "Mods" / "hostmod" / "mod.json";
	ASSERT_TRUE(fs::create_directories(privateDefinition.parent_path()));
	{
		std::ofstream original(privateDefinition);
		original << "PRIVATE_VERSION";
	}
	const auto makeZip = [](const fs::path & path, const std::string & definitionPath) -> bool
	{
		zipFile writer = zipOpen(path.string().c_str(), APPEND_STATUS_CREATE);
		if(!writer)
			return false;
		const std::string payload = R"({"name":"LAN test","version":"1.0"})";
		const bool valid = zipOpenNewFileInZip(writer, definitionPath.c_str(), nullptr,
			nullptr, 0, nullptr, 0, nullptr, Z_DEFLATED, Z_DEFAULT_COMPRESSION) == ZIP_OK
			&& zipWriteInFileInZip(writer, payload.data(), static_cast<unsigned int>(payload.size())) == ZIP_OK
			&& zipCloseFileInZip(writer) == ZIP_OK;
		return zipClose(writer, nullptr) == ZIP_OK && valid;
	};
	const auto good = base / "good.zip";
	ASSERT_TRUE(makeZip(good, "hostmod/mod.json"));
	const auto digest = ModArchiveDigest::sha256File(good, LanModArchiveCache::maxArchiveBytes);
	ASSERT_TRUE(digest);
#ifdef _WIN32
	// Exercise cache publication and ZIP extraction beyond the legacy Win32 path limit.
	const auto longGuest = base / std::string(110, 'l');
	const auto longData = LanModArchiveCache::persistentDataPath(longGuest);
	ASSERT_TRUE(longData);
	const auto cleanupLongGuest = vstd::makeScopeGuard([&](){ std::error_code ec; fs::remove_all(*longData, ec); });
	const auto longCached = LanModArchiveCache::publishVerifiedArchive(longGuest, "hostmod", *digest, good);
	ASSERT_TRUE(longCached);
	EXPECT_GT(longCached->native().size(), static_cast<std::size_t>(MAX_PATH));
	EXPECT_EQ(LanModArchiveCache::findVerifiedArchive(longGuest, "hostmod", *digest), longCached);
	EXPECT_EQ(LanModArchiveCache::publishVerifiedArchive(longGuest, "hostmod", *digest, good), longCached);
	const auto longStaged = LanModPackageStage::stageVerifiedArchive(longGuest, "hostmod", *digest);
	ASSERT_TRUE(longStaged);
	EXPECT_TRUE(fs::is_regular_file(*longStaged / "mod.json"));
#endif
	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(base / "guest", "hostmod", *digest, good));
	// Exercise the exact cached-join preflight used by CModHandler with a mixed
	// offer: cached host root, installed-but-disabled local mod and personal extra.
	const auto mixedGuest = base / "mixed-guest";
	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(mixedGuest, "hostmod", *digest, good));
	const ModArchiveManifest mixedManifest{{"hostmod", {*digest, static_cast<std::int64_t>(fs::file_size(good))}}};
	const ModListVerificationStatus mixedStatuses{
		{"hostmod", ModVerificationStatus::NOT_INSTALLED},
		{"localmod", ModVerificationStatus::DISABLED},
		{"personalmod", ModVerificationStatus::EXCESSIVE}
	};
	const std::vector<TModID> mixedInstalled{"localmod", "personalmod"};
	auto conflictingStatuses = mixedStatuses;
	conflictingStatuses["zprivate"] = ModVerificationStatus::VERSION_MISMATCH;
	EXPECT_FALSE(LanModPackageStage::prepareCachedHostPlan(conflictingStatuses, mixedManifest, mixedInstalled, mixedGuest));
	const auto mixedData = LanModArchiveCache::persistentDataPath(mixedGuest);
	ASSERT_TRUE(mixedData);
	EXPECT_FALSE(fs::exists(*mixedData / "lan-mod-staged"));
	const auto mixed = LanModPackageStage::prepareCachedHostPlan(mixedStatuses, mixedManifest, mixedInstalled, mixedGuest);
	ASSERT_TRUE(mixed);
	EXPECT_EQ(mixed->staged, (ModArchiveHashes{{"hostmod", *digest}}));
	EXPECT_EQ(mixed->plan.activate, (std::set<TModID>{"hostmod", "localmod"}));
	EXPECT_EQ(mixed->plan.deactivate, (std::set<TModID>{"personalmod"}));
	EXPECT_TRUE(mixed->plan.downloadOrUpdate.empty());
	EXPECT_TRUE(mixed->plan.reuseCachedArchive.empty());

	const auto staged = LanModPackageStage::stageVerifiedArchive(base / "guest", "hostmod", *digest);
	ASSERT_TRUE(staged);
	EXPECT_TRUE(fs::is_regular_file(*staged / "mod.json"));
	EXPECT_NE(staged->parent_path().parent_path().parent_path(), privateDefinition.parent_path());
	std::ifstream stillPrivate(privateDefinition);
	std::string value;
	std::getline(stillPrivate, value);
	EXPECT_EQ(value, "PRIVATE_VERSION");
	EXPECT_EQ(LanModPackageStage::stageVerifiedArchive(base / "guest", "hostmod", *digest), staged);
	EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(base / "guest", "hostmod", *digest));

	// A private version must never be shadowed, not even by a fully cached ZIP.
	CFilesystemList privateView;
	CFilesystemList privateContent;
	privateView.addLoader(std::make_unique<CFilesystemLoader>("MODS/HOSTMOD/",
		boost::filesystem::path(privateDefinition.parent_path().native()), 64, true), false);
	EXPECT_FALSE(LanModPackageStage::mountControlledStagedMods(privateView, privateContent,
		base / "guest", {{"hostmod", *digest}}));

	// Without a private version the same staged package participates in actual
	// VCMI mod discovery under its canonical MODS/<ROOT>/MOD resource name.
	CFilesystemList guestView;
	CFilesystemList guestContent;
	ASSERT_TRUE(LanModPackageStage::mountControlledStagedMods(guestView, guestContent,
		base / "guest", {{"hostmod", *digest}}));
	const ResourcePath modDefinition("MODS/HOSTMOD/MOD", EResType::JSON);
	const auto definition = guestView.getResourceName(modDefinition);
	const auto contentDefinition = guestContent.getResourceName(modDefinition);
	ASSERT_TRUE(definition);
	ASSERT_TRUE(contentDefinition);
	EXPECT_EQ(fs::path(definition->native()), *staged / "mod.json");
	EXPECT_EQ(fs::path(contentDefinition->native()), *staged / "mod.json");
	EXPECT_FALSE(guestView.existsResource(ResourcePath("MODS/UNRELATED/MOD", EResType::JSON)));

	const auto malicious = base / "traversal.zip";
	ASSERT_TRUE(makeZip(malicious, "../mod.json"));
	const auto badDigest = ModArchiveDigest::sha256File(malicious, LanModArchiveCache::maxArchiveBytes);
	ASSERT_TRUE(badDigest);
	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(base / "guest", "hostmod", *badDigest, malicious));
	EXPECT_FALSE(LanModPackageStage::stageVerifiedArchive(base / "guest", "hostmod", *badDigest));
	EXPECT_FALSE(fs::exists(base / "guest" / "lan-mod-staged" / "mod.json"));
}


TEST(LanModSyncTest, LanLobbyPreviewShowsOnlyActionsActuallyAvailableToGuest)
{
	using Action = LanModPreviewAction;
	using Status = ModVerificationStatus;
	using Archive = LanArchivePreviewState;
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::FULL_MATCH, Archive::UNAVAILABLE, false, false), Action::NONE);
	// Installed-only preparation is usable without a host archive.
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::DISABLED, Archive::UNAVAILABLE, false, true), Action::ENABLE);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::EXCESSIVE, Archive::UNAVAILABLE, false, true), Action::DISABLE);
	// Mixed preparation can activate/deactivate local mods along with host packages.
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::DISABLED, Archive::UNAVAILABLE, true, false), Action::ENABLE);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::EXCESSIVE, Archive::UNAVAILABLE, true, false), Action::DISABLE);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::NOT_INSTALLED, Archive::VERIFIED_IN_CACHE, true, false), Action::USE_CACHE);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::NOT_INSTALLED, Archive::OFFERED_BY_HOST, true, false), Action::DOWNLOAD);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::NOT_INSTALLED, Archive::UNAVAILABLE, true, false), Action::MANUAL);
	// A busy/full/incompatible room, unsupported relaunch platform or incomplete
	// offer cannot promise automatic preparation of any part of the mod set.
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::DISABLED, Archive::UNAVAILABLE, false, false), Action::MANUAL);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::EXCESSIVE, Archive::UNAVAILABLE, false, false), Action::MANUAL);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::NOT_INSTALLED, Archive::OFFERED_BY_HOST, false, false), Action::MANUAL);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::NOT_INSTALLED, Archive::VERIFIED_IN_CACHE, false, false), Action::MANUAL);
	// Private versions are never silently replaced by host archives.
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::VERSION_MISMATCH, Archive::OFFERED_BY_HOST, true, false), Action::PRIVATE_CONFLICT);
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(Status::NOT_INSTALLED, Archive::VERIFIED_IN_CACHE, false, false, true), Action::PRIVATE_CONFLICT);
}

TEST(LanModSyncTest, GuestPreparesOnlyCompleteHostArchiveOffersWithoutPrivateVersionConflicts)
{
	const ModListVerificationStatus required = {
		{"disabledlocal", ModVerificationStatus::DISABLED},
		{"missingone", ModVerificationStatus::NOT_INSTALLED},
		{"missingtwo.submod", ModVerificationStatus::NOT_INSTALLED},
		{"personalonly", ModVerificationStatus::EXCESSIVE}
	};
	const std::vector<TModID> installed = {"disabledlocal", "personalonly"};
	LanArchivePreview available = {
		{"missingone", LanArchivePreviewState::OFFERED_BY_HOST},
		{"missingtwo", LanArchivePreviewState::UNAVAILABLE}
	};
	// A partial host offer must not expose Prepare or start any TCP transfer.
	EXPECT_FALSE(ModVerificationInfo::canPrepareMissingHostArchives(required, available, installed));
	available["missingtwo"] = LanArchivePreviewState::VERIFIED_IN_CACHE;
	// One downloaded root and one previously verified root can be prepared together.
	EXPECT_TRUE(ModVerificationInfo::canPrepareMissingHostArchives(required, available, installed));
	available["missingone"] = LanArchivePreviewState::VERIFIED_IN_CACHE;
	EXPECT_TRUE(ModVerificationInfo::canPrepareMissingHostArchives(required, available, installed));
	// A private root with a missing submod must never be shadowed.
	auto withPrivateRoot = installed;
	withPrivateRoot.push_back("missingtwo");
	EXPECT_FALSE(ModVerificationInfo::canPrepareMissingHostArchives(required, available, withPrivateRoot));
	const auto missingSubmodStatus = required.at("missingtwo.submod");
	EXPECT_TRUE(ModVerificationInfo::hasPrivateLanModConflict("missingtwo.submod", missingSubmodStatus, withPrivateRoot));
	EXPECT_FALSE(ModVerificationInfo::hasPrivateLanModConflict("missingtwo.submod", missingSubmodStatus, installed));
	EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(missingSubmodStatus, available.at("missingtwo"), false, false,
		ModVerificationInfo::hasPrivateLanModConflict("missingtwo.submod", missingSubmodStatus, withPrivateRoot)),
		LanModPreviewAction::PRIVATE_CONFLICT);
	EXPECT_TRUE(ModVerificationInfo::hasPrivateLanModConflict("missingone", ModVerificationStatus::VERSION_MISMATCH, installed));
	EXPECT_FALSE(ModVerificationInfo::hasPrivateLanModConflict("disabledlocal", ModVerificationStatus::DISABLED, installed));
	// Available host packages cannot solve an installed version conflict.
	auto withWrongVersion = required;
	withWrongVersion["missingone"] = ModVerificationStatus::VERSION_MISMATCH;
	EXPECT_FALSE(ModVerificationInfo::canPrepareMissingHostArchives(withWrongVersion, available, installed));
	EXPECT_FALSE(ModVerificationInfo::canPrepareMissingHostArchives(
		{{"disabledlocal", ModVerificationStatus::DISABLED}}, available, installed));
}

TEST(LanModSyncTest, HostArchiveConsentIdentifiesEachRootAndActiveSubmodBeforeTrust)
{
	ModCompatibilityInfo hostMods;
	ModVerificationInfo first;
	first.version = CModVersion::fromString("1.0");
	hostMods["lan-first"] = first;
	ModVerificationInfo child;
	child.version = CModVersion::fromString("2.0");
	hostMods["lan-second.units"] = child;
	const ModArchiveManifest archives = {
		{"lan-first", {std::string(64, 'a'), 4096}},
		{"lan-second", {std::string(64, 'b'), 8192}},
		{"lan-hidden", {std::string(64, 'c'), 16384}}
	};
	const LanArchivePreview availability = {
		{"lan-first", LanArchivePreviewState::OFFERED_BY_HOST},
		{"lan-second", LanArchivePreviewState::VERIFIED_IN_CACHE},
		{"lan-hidden", LanArchivePreviewState::UNAVAILABLE}
	};
	const auto descriptions = ModVerificationInfo::describeLanArchiveConsent(hostMods, availability, archives);
	ASSERT_EQ(descriptions.size(), 2);
	EXPECT_NE(descriptions.at(0).find("lan-first (" + first.version.toString() + ")"), std::string::npos);
	EXPECT_NE(descriptions.at(0).find(std::string(12, 'a')), std::string::npos);
	EXPECT_NE(descriptions.at(1).find("lan-second.units (" + child.version.toString() + ")"), std::string::npos);
	EXPECT_NE(descriptions.at(1).find(std::string(12, 'b')), std::string::npos);
	for(const auto & description : descriptions)
		EXPECT_EQ(description.find("lan-hidden"), std::string::npos);
}

TEST(LanModSyncTest, HostOfferConsentPersistsForIdenticalContentOnly)
{
	namespace fs = std::filesystem;
	const auto userData = fs::temp_directory_path() / ("vcmi-lan-consent-" + LanRelaunchToken::generate());
	const auto offer = LanRelaunchToken::generate();
	const auto changedOffer = LanRelaunchToken::generate();
	ASSERT_NE(offer, changedOffer);
	EXPECT_FALSE(LanModArchiveCache::hasApprovedHostOffer(userData, offer));
	EXPECT_FALSE(LanModArchiveCache::rememberApprovedHostOffer(userData, "invalid-digest"));
	ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(userData, offer));
	EXPECT_TRUE(LanModArchiveCache::hasApprovedHostOffer(userData, offer));
	EXPECT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(userData, offer));
	EXPECT_FALSE(LanModArchiveCache::hasApprovedHostOffer(userData, changedOffer));
	std::error_code cleanup;
	fs::remove_all(userData, cleanup);
}

TEST(LanModSyncTest, OnlyMatchingControlledRelaunchMountsSelectedLANRoot)
{
	JsonNode settings;
	settings["activePreset"].String() = "personal";
	settings["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	settings["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = settings.toCompactString();
	LanModSessionState::begin(settings);
	const std::string digest(64, 'a');
	const ModArchiveHashes selected = {{"hostmod", digest}};
	LanModSessionState::setStagedMods(settings, selected);
	const auto token = LanRelaunchToken::generate();
	LanModSessionState::prepareControlledRelaunch(settings, token);
	EXPECT_EQ(LanModSessionState::stagedModsForControlledRelaunch(settings, token), selected);
	EXPECT_TRUE(LanModSessionState::stagedModsForControlledRelaunch(settings, LanRelaunchToken::generate()).empty());
	EXPECT_TRUE(LanModSessionState::stagedModsForControlledRelaunch(settings, "").empty());

	EXPECT_EQ(LanModSessionState::recoverOnStartup(settings, token), LanSessionStartupAction::RESUMED);
	EXPECT_TRUE(LanModSessionState::stagedModsForControlledRelaunch(settings, token).empty());
	EXPECT_TRUE(LanModSessionState::restore(settings));
	EXPECT_EQ(settings.toCompactString(), original);
}

TEST(LanModSyncTest, RegisteredLobbyGuestFetchesAndMountsRealZipOnlyOnceOverTcp)
{
	namespace fs = std::filesystem;
	const auto directory = fs::temp_directory_path() / ("vcmi-lan-chunk-transport-" + LanRelaunchToken::generate());
	const auto shares = directory / "host" / "lan-mod-shares";
	const auto guestData = directory / "guest";
	const auto concurrentGuestData = directory / "guest-concurrent";
	ASSERT_TRUE(fs::create_directories(shares));
	// A real, redistributable ZIP must pass the whole host TCP -> guest cache ->
	// isolated mod discovery path. Store the payload without compression so the
	// production chunk transport necessarily crosses the 64 KiB boundary.
	const auto archivePath = shares / "hostmod.zip";
	{
		zipFile writer = zipOpen(archivePath.string().c_str(), APPEND_STATUS_CREATE);
		ASSERT_NE(writer, nullptr);
		const auto addStoredFile = [writer](const std::string & name, const std::string & data)
		{
			if(zipOpenNewFileInZip(writer, name.c_str(), nullptr,
				nullptr, 0, nullptr, 0, nullptr, 0, 0) != ZIP_OK)
				return false;
			const bool written = zipWriteInFileInZip(writer, data.data(),
				static_cast<unsigned int>(data.size())) == ZIP_OK;
			return zipCloseFileInZip(writer) == ZIP_OK && written;
		};
		ASSERT_TRUE(addStoredFile("hostmod/mod.json",
			R"({"name":"LAN test host mod","version":"1.0","author":"VCMI test","modType":"Mechanics","settings":{}})"));
		ASSERT_TRUE(addStoredFile("hostmod/assets/payload.bin", std::string(64 * 1024 + 37, 'a')));
		ASSERT_EQ(zipClose(writer, nullptr), ZIP_OK);
	}
	const auto archiveBytes = fs::file_size(archivePath);
	ASSERT_GT(archiveBytes, 64U * 1024U);
	ASSERT_LT(archiveBytes, 128U * 1024U);
	ModCompatibilityInfo activeMods;
	ModVerificationInfo root;
	root.name = "LAN test host mod";
	activeMods.emplace("hostmod", root);
	const auto manifest = ModVerificationInfo::buildHostArchiveManifest(activeMods, directory / "host");
	ASSERT_EQ(manifest.size(), 1);
	const auto digest = manifest.at("hostmod").sha256;
	const ModArchiveHashes hashes = {{"hostmod", digest}};
	const ModListVerificationStatus missing = {{"hostmod", ModVerificationStatus::NOT_INSTALLED}};

	// The new packet IDs must travel through VCMI's production serializer,
	// independently of the old lobby preview packet layouts.
	LobbyQueryLanModArchiveChunk sample;
	sample.rootId = "hostmod";
	sample.sha256 = digest;
	auto roundTrip = CMemorySerializer::deepCopy<CPack>(sample);
	ASSERT_NE(dynamic_cast<LobbyQueryLanModArchiveChunk *>(roundTrip.get()), nullptr);
	EXPECT_EQ(dynamic_cast<LobbyQueryLanModArchiveChunk *>(roundTrip.get())->sha256, digest);

	auto network = INetworkHandler::createHandler();
	struct Host final : INetworkServerListener
	{
		std::map<NetworkConnectionPtr, std::unique_ptr<GameConnection>> peers;
		std::map<NetworkConnectionPtr, std::unique_ptr<LanHostArchiveTransfer>> transfers;
		ModCompatibilityInfo mods;
		fs::path userData;
		int requests = 0;
		std::size_t sentBytes = 0;

		void onNewConnection(const NetworkConnectionPtr & connection) override
		{
			auto & peer = peers[connection] = std::make_unique<GameConnection>(connection);
			peer->enterLobbyConnectionMode();
		}
		void onDisconnected(const NetworkConnectionPtr & connection, const std::string &) override
		{
			transfers.erase(connection);
			peers.erase(connection);
		}
		void onPacketReceived(const NetworkConnectionPtr & connection, const std::vector<std::byte> & buffer) override
		{
			auto & peer = *peers.at(connection);
			auto packet = peer.retrievePack(buffer);
			if(auto * join = dynamic_cast<LobbyClientConnected *>(packet.get()))
			{
				peer.connectionID = GameConnectionID::FIRST_CONNECTION;
				LobbyClientConnected accepted = *join;
				accepted.clientId = peer.connectionID;
				accepted.hostClientId = peer.connectionID;
				peer.sendPack(accepted);
				return;
			}
			if(auto * request = dynamic_cast<LobbyQueryLanModArchiveChunk *>(packet.get()))
			{
				if(peer.connectionID == GameConnectionID::INVALID)
					return;
				++requests;
				LobbyLanModArchiveChunk response;
				response.rootId = request->rootId;
				response.sha256 = request->sha256;
				response.offset = request->offset;
				if(request->offset == 0)
				{
					transfers.erase(connection);
					if(auto transfer = LanHostArchiveTransfer::open(mods, userData,
						request->rootId, request->sha256))
						transfers.emplace(connection, std::move(transfer));
				}
				const auto transfer = transfers.find(connection);
				if(transfer != transfers.end())
				{
					const auto chunk = transfer->second->next(request->rootId, request->sha256, request->offset);
					if(chunk)
					{
						response.granted = true;
						response.totalBytes = chunk->totalBytes;
						response.data = chunk->data;
						sentBytes += response.data.size();
					}
					if(!chunk || transfer->second->complete())
						transfers.erase(transfer);
				}
				peer.sendPack(response);
			}
		}
	} host;
	host.mods = activeMods;
	host.userData = directory / "host";

	struct Guest final : INetworkClientListener
	{
		NetworkConnectionPtr connection;
		std::unique_ptr<GameConnection> peer;
		fs::path userData;
		ModArchiveHashes hashes;
		std::string failure;
		std::string uuid = "11111111-1111-4111-8111-111111111111";
		std::size_t receivedBytes = 0;
		std::size_t expectedBytes = 0;
		std::string receivedArchive;
		bool done = false;

		bool canMountVerifiedHostRoot()
		{
			const auto staged = LanModPackageStage::stageVerifiedArchive(
				userData, "hostmod", hashes.at("hostmod"));
			CFilesystemList discovery;
			CFilesystemList content;
			const ResourcePath definition("MODS/HOSTMOD/MOD", EResType::JSON);
			if(!staged || !LanModPackageStage::mountControlledStagedMods(discovery, content, userData, hashes)
				|| !discovery.existsResource(definition) || !content.existsResource(definition))
			{
				failure = "Verified host archive is not visible to LAN mod discovery";
				return false;
			}
			const auto path = discovery.getResourceName(definition);
			const auto contentPath = content.getResourceName(definition);
			if(!path || !contentPath || fs::path(path->native()) != *staged / "mod.json"
				|| fs::path(contentPath->native()) != *staged / "mod.json")
			{
				failure = "Staged host mod resolves to an unexpected path";
				return false;
			}
			return true;
		}

		void onConnectionFailed(const std::string & error) override { failure = error; }
		void onConnectionEstablished(const NetworkConnectionPtr & ready) override
		{
			connection = ready;
			peer = std::make_unique<GameConnection>(ready);
			peer->enterLobbyConnectionMode();
			LobbyClientConnected join;
			join.uuid = uuid;
			join.names = {"LAN guest"};
			join.mode = EStartMode::NEW_GAME;
			peer->sendPack(join);
		}
		void onDisconnected(const NetworkConnectionPtr &, const std::string & error) override
		{
			if(!done)
				failure = error;
		}
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & buffer) override
		{
			auto packet = peer->retrievePack(buffer);
			if(dynamic_cast<LobbyClientConnected *>(packet.get()))
			{
				const auto plan = ModVerificationInfo::buildSyncPlanFromPersistentCache(
					{{"hostmod", ModVerificationStatus::NOT_INSTALLED}}, hashes, userData);
				if(plan.reuseCachedArchive.contains("hostmod"))
				{
					// The second join must actually mount the cached ZIP, not just
					// skip downloading it based on its digest.
					done = canMountVerifiedHostRoot();
					return;
				}
				LobbyQueryLanModArchiveChunk request;
				request.rootId = "hostmod";
				request.sha256 = hashes.at("hostmod");
				peer->sendPack(request);
			}
			else if(const auto * chunk = dynamic_cast<LobbyLanModArchiveChunk *>(packet.get()))
			{
				if(!chunk->granted || chunk->data.empty() || chunk->data.size() > 64 * 1024
					|| chunk->totalBytes != expectedBytes || chunk->sha256 != hashes.at("hostmod")
					|| chunk->offset != receivedArchive.size())
				{
					failure = "Host returned an invalid archive chunk";
					return;
				}
				receivedArchive += chunk->data;
				receivedBytes += chunk->data.size();
				if(receivedArchive.size() < expectedBytes)
				{
					LobbyQueryLanModArchiveChunk request;
					request.rootId = "hostmod";
					request.sha256 = hashes.at("hostmod");
					request.offset = receivedArchive.size();
					peer->sendPack(request);
					return;
				}
				const auto staged = userData.parent_path() / (userData.filename().string() + "-staged.zip");
				std::ofstream output(staged, std::ios::binary);
				output.write(receivedArchive.data(), static_cast<std::streamsize>(receivedArchive.size()));
				output.close();
				if(!LanModArchiveCache::publishVerifiedArchive(userData, "hostmod", chunk->sha256, staged))
				{
					failure = "Could not verify and publish the received archive";
					return;
				}
				done = canMountVerifiedHostRoot();
			}
		}
	};

	auto server = network->createServerTCP(host);
	const auto port = server->start(0);
	ASSERT_NE(port, 0);
	Guest first;
	first.userData = guestData;
	first.hashes = hashes;
	first.expectedBytes = archiveBytes;
	Guest concurrent;
	concurrent.userData = concurrentGuestData;
	concurrent.hashes = hashes;
	concurrent.expectedBytes = archiveBytes;
	concurrent.uuid = "22222222-2222-4222-8222-222222222222";
	// Both real TCP guests request the same host ZIP at once. Each registered
	// connection must have its own stream offset and verified cache.
	network->connectToRemote(first, "127.0.0.1", port);
	network->connectToRemote(concurrent, "127.0.0.1", port);
	network->getContext().run_for(std::chrono::milliseconds(1500));
	EXPECT_TRUE(first.failure.empty()) << first.failure;
	EXPECT_TRUE(concurrent.failure.empty()) << concurrent.failure;
	ASSERT_TRUE(first.done);
	ASSERT_TRUE(concurrent.done);
	EXPECT_EQ(first.receivedBytes, archiveBytes);
	EXPECT_EQ(concurrent.receivedBytes, archiveBytes);
	EXPECT_EQ(host.requests, 4); // Each guest crosses the 64 KiB boundary independently.
	EXPECT_EQ(host.sentBytes, archiveBytes * 2);
	ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(guestData, "hostmod", digest));
	ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(concurrentGuestData, "hostmod", digest));
	first.connection->close();
	concurrent.connection->close();

	Guest second;
	second.userData = guestData;
	second.hashes = hashes;
	second.expectedBytes = archiveBytes;
	network->getContext().restart();
	network->connectToRemote(second, "127.0.0.1", port);
	network->getContext().run_for(std::chrono::milliseconds(1500));
	EXPECT_TRUE(second.failure.empty()) << second.failure;
	EXPECT_TRUE(second.done);
	EXPECT_EQ(second.receivedBytes, 0);
	EXPECT_EQ(host.requests, 4); // Repeated join never requests cached bytes.
	EXPECT_EQ(host.sentBytes, archiveBytes * 2);
	network->stop();
	std::error_code cleanup;
	fs::remove_all(directory, cleanup);
}

TEST(LanModSyncTest, HostPreflightReportsUnpublishedGameplayRootsBeforeGuestsJoin)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-host-preflight-" + LanRelaunchToken::generate());
	const fs::path shared = directory / "lan-mod-shares";
	ASSERT_TRUE(fs::create_directories(shared));
	std::ofstream(shared / "shared.zip", std::ios::binary) << "abc";
	std::ofstream(shared / "empty.zip", std::ios::binary).close();

	ModVerificationInfo gameplay;
	ModVerificationInfo cosmetic;
	cosmetic.impactsGameplay = false;
	const ModCompatibilityInfo activeMods = {
		{"core", gameplay},
		{"shared", cosmetic},
		{"shared.units", gameplay},
		{"missing.units", gameplay},
		{"missing.units.extra", gameplay},
		{"empty", gameplay},
		{"cosmetic", cosmetic}
	};

	EXPECT_EQ(ModVerificationInfo::findUnpublishedHostGameplayRoots(activeMods, directory),
		(std::set<TModID>{"empty", "missing"}));
	const auto before = ModVerificationInfo::buildHostArchiveManifest(activeMods, directory);
	ASSERT_EQ(before.size(), 1);
	EXPECT_TRUE(before.contains("shared"));

	std::ofstream(shared / "missing.zip", std::ios::binary) << "new package";
	EXPECT_EQ(ModVerificationInfo::findUnpublishedHostGameplayRoots(activeMods, directory),
		(std::set<TModID>{"empty"}));
	const auto after = ModVerificationInfo::buildHostArchiveManifest(activeMods, directory);
	EXPECT_TRUE(after.contains("missing"));
	EXPECT_FALSE(after.contains("empty"));

	fs::remove_all(directory);
}

TEST(LanModSyncTest, NativeHostPublishesOnlyApprovedRootsForVerifiedGuestReuse)
{
	namespace fs = std::filesystem;
	const auto directory = fs::temp_directory_path() / ("vcmi-native-lan-share-" + LanRelaunchToken::generate());
	const auto host = directory / "host";
	const auto guest = directory / "guest";
	const auto cleanup = vstd::makeScopeGuard([&]()
	{
		std::error_code error;
		fs::remove_all(directory, error);
	});
	const auto createRoot = [&](const std::string & root)
	{
		fs::create_directories(host / "Mods" / root);
		std::ofstream(host / "Mods" / root / "mod.json") << R"({"name":"LAN native fixture","version":"1.0"})";
	};
	createRoot("native-share");
	createRoot("native-private");
	createRoot("native-later");
	createRoot("native-forbidden");
	createRoot("native-existing");
	fs::create_directories(host / "lan-mod-shares");
	std::ofstream(host / "lan-mod-shares" / "native-existing.zip");
	fs::create_directories(host / "Mods" / "native-share" / "Mods" / "units");
	std::ofstream(host / "Mods" / "native-share" / "Mods" / "units" / "mod.json")
		<< R"({"name":"Units","version":"1.0"})";
	std::ofstream(host / "Mods" / "native-forbidden" / "H3sprite.lod") << "synthetic forbidden fixture";
	fs::create_directories(guest);

	ModVerificationInfo gameplay;
	gameplay.impactsGameplay = true;
	const ModCompatibilityInfo mods = {
		{"native-share.units", gameplay}, {"native-private", gameplay}, {"native-forbidden", gameplay},
		{"native-existing", gameplay}, {"native-not-installed", gameplay}, {"native-later", gameplay}
	};
	const std::atomic<bool> cancelled{false};
	EXPECT_TRUE(ModVerificationInfo::buildHostArchiveManifest(mods, host).empty());
	EXPECT_EQ(ModVerificationInfo::findNativeHostPublicationCandidates(mods, host),
		(std::set<TModID>{"native-share", "native-private", "native-forbidden", "native-later"}));
	EXPECT_EQ(LanHostModPublisher::publishApprovedMissingRoots(mods, {"native-share", "native-forbidden", "native-existing", "native-not-installed"}, host, cancelled),
		(std::set<TModID>{"native-share"}));
	const auto manifest = ModVerificationInfo::buildHostArchiveManifest(mods, host);
	ASSERT_EQ(manifest.size(), 1);
	ASSERT_TRUE(manifest.contains("native-share"));
	const auto digest = manifest.at("native-share").sha256;
	const auto archive = host / "lan-mod-shares" / "native-share.zip";
	EXPECT_FALSE(fs::exists(host / "lan-mod-shares" / "native-private.zip"));
	EXPECT_FALSE(fs::exists(host / "lan-mod-shares" / "native-forbidden.zip"));
	EXPECT_EQ(fs::file_size(host / "lan-mod-shares" / "native-existing.zip"), 0);
	EXPECT_EQ(ModVerificationInfo::findNativeHostPublicationCandidates(mods, host),
		(std::set<TModID>{"native-private", "native-forbidden", "native-later"}));

	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(guest, "native-share", digest, archive));
	const auto staged = LanModPackageStage::stageVerifiedArchive(guest, "native-share", digest);
	ASSERT_TRUE(staged);
	EXPECT_TRUE(fs::is_regular_file(*staged / "Mods" / "units" / "mod.json"));
	EXPECT_FALSE(fs::exists(guest / "Mods" / "native-share"));
	EXPECT_TRUE(LanHostModPublisher::publishApprovedMissingRoots(mods, {"native-share"}, host, cancelled).empty());
	EXPECT_EQ(ModVerificationInfo::buildHostArchiveManifest(mods, host).at("native-share").sha256, digest);
	EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(guest, "native-share", digest));

	// A locally installed guest can confirm the same mod list while the
	// host publishes another root. Archive-based consent remains offer-bound.
	const auto installedOnlyApproval = ModVerificationInfo::fingerprintHostMods(mods);
	const auto archiveApproval = ModVerificationInfo::fingerprintLanHostOffer(mods, manifest);
	// A later, separate approval publishes only that root. Declined content stays private.
	EXPECT_EQ(LanHostModPublisher::publishApprovedMissingRoots(mods, {"native-share", "native-later"}, host, cancelled),
		(std::set<TModID>{"native-later"}));
	const auto updatedManifest = ModVerificationInfo::buildHostArchiveManifest(mods, host);
	ASSERT_EQ(updatedManifest.size(), 2);
	EXPECT_TRUE(updatedManifest.contains("native-later"));
	EXPECT_FALSE(updatedManifest.contains("native-private"));
	EXPECT_FALSE(fs::exists(host / "lan-mod-shares" / "native-private.zip"));
	EXPECT_EQ(updatedManifest.at("native-share").sha256, digest);
	EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(guest, "native-share", digest));
	EXPECT_EQ(installedOnlyApproval, ModVerificationInfo::fingerprintHostMods(mods));
	EXPECT_NE(archiveApproval, ModVerificationInfo::fingerprintLanHostOffer(mods, updatedManifest));
	EXPECT_TRUE(ModVerificationInfo::matchesLanRejoinApproval(mods, updatedManifest, installedOnlyApproval, true));
	EXPECT_FALSE(ModVerificationInfo::matchesLanRejoinApproval(mods, updatedManifest, archiveApproval, false));
	auto changedMods = mods;
	changedMods.at("native-share.units").version = CModVersion::fromString("2.0");
	EXPECT_NE(installedOnlyApproval, ModVerificationInfo::fingerprintHostMods(changedMods));
	EXPECT_FALSE(ModVerificationInfo::matchesLanRejoinApproval(changedMods, updatedManifest, installedOnlyApproval, true));

	// The host upgrades one installed submod. Its prior native ZIP is not an
	// offer for the new gameplay list, and the other root stays a cache hit.
	const auto laterDigest = updatedManifest.at("native-later").sha256;
	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(guest, "native-later", laterDigest,
		host / "lan-mod-shares" / "native-later.zip"));
	std::ofstream(host / "Mods" / "native-share" / "Mods" / "units" / "mod.json", std::ios::trunc)
		<< R"({"name":"Units","version":"2.0"})";
	const auto beforeRefresh = ModVerificationInfo::buildHostArchiveManifest(changedMods, host);
	EXPECT_FALSE(beforeRefresh.contains("native-share"));
	EXPECT_EQ(beforeRefresh.at("native-later").sha256, laterDigest);
	EXPECT_EQ(LanHostModPublisher::publishApprovedMissingRoots(changedMods, {"native-share", "native-later"}, host, cancelled),
		(std::set<TModID>{"native-share"}));

	const auto refreshed = ModVerificationInfo::buildHostArchiveManifest(changedMods, host);
	ASSERT_TRUE(refreshed.contains("native-share"));
	const auto freshDigest = refreshed.at("native-share").sha256;
	EXPECT_NE(freshDigest, digest);
	EXPECT_EQ(refreshed.at("native-later").sha256, laterDigest);
	const auto freshArchive = ModVerificationInfo::hostArchivePathForRoot(changedMods, host, "native-share");
	EXPECT_NE(freshArchive, archive);
	ASSERT_TRUE(fs::is_regular_file(freshArchive));
	EXPECT_EQ(ModArchiveDigest::sha256File(archive, LanModArchiveCache::maxArchiveBytes), std::optional<std::string>(digest));
	EXPECT_FALSE(LanHostArchiveTransfer::open(changedMods, host, "native-share", digest));
	const ModListVerificationStatus needs{
		{"native-share.units", ModVerificationStatus::NOT_INSTALLED},
		{"native-later", ModVerificationStatus::NOT_INSTALLED}
	};
	const auto availability = ModVerificationInfo::inspectHostArchiveAvailability(needs, refreshed, guest);
	EXPECT_EQ(availability.at("native-share"), LanArchivePreviewState::OFFERED_BY_HOST);
	EXPECT_EQ(availability.at("native-later"), LanArchivePreviewState::VERIFIED_IN_CACHE);
	EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availability, refreshed),
		static_cast<std::uint64_t>(refreshed.at("native-share").bytes));

	// Read the new ZIP through the same pinned transfer used by a registered
	// guest, then verify and stage it without destroying the earlier cache.
	auto transfer = LanHostArchiveTransfer::open(changedMods, host, "native-share", freshDigest);
	ASSERT_TRUE(transfer);
	const auto received = directory / "refreshed.zip";
	{
		std::ofstream output(received, std::ios::binary);
		std::int64_t offset = 0;
		while(!transfer->complete())
		{
			const auto chunk = transfer->next("native-share", freshDigest, offset);
			ASSERT_TRUE(chunk);
			ASSERT_FALSE(chunk->data.empty());
			output.write(chunk->data.data(), static_cast<std::streamsize>(chunk->data.size()));
			offset += static_cast<std::int64_t>(chunk->data.size());
		}
		ASSERT_TRUE(output.good());
		EXPECT_EQ(offset, refreshed.at("native-share").bytes);
	}
	transfer.reset();
	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(guest, "native-share", freshDigest, received));
	const auto newStage = LanModPackageStage::stageVerifiedArchive(guest, "native-share", freshDigest);
	ASSERT_TRUE(newStage);
	EXPECT_TRUE(fs::is_regular_file(*newStage / "Mods" / "units" / "mod.json"));
	EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(guest, "native-share", digest));
	EXPECT_TRUE(LanHostModPublisher::publishApprovedMissingRoots(changedMods, {"native-share", "native-later"}, host, cancelled).empty());
	EXPECT_EQ(ModVerificationInfo::buildHostArchiveManifest(changedMods, host).at("native-share").sha256, freshDigest);
	EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(
		ModVerificationInfo::inspectHostArchiveAvailability(needs, refreshed, guest), refreshed), 0U);

	// If the owner explicitly replaces the base share, the marker no longer
	// owns its bytes. It becomes a manual share and is never superseded.
	fs::copy_file(freshArchive, archive, fs::copy_options::overwrite_existing);
	auto thirdVersion = changedMods;
	thirdVersion.at("native-share.units").version = CModVersion::fromString("3.0");
	EXPECT_EQ(ModVerificationInfo::hostArchivePathForRoot(thirdVersion, host, "native-share"), archive);
	EXPECT_TRUE(LanHostModPublisher::publishApprovedMissingRoots(thirdVersion, {"native-share"}, host, cancelled).empty());
	EXPECT_EQ(ModVerificationInfo::buildHostArchiveManifest(thirdVersion, host).at("native-share").sha256, freshDigest);
}

TEST(LanModSyncTest, HostStagedArchiveManifestFeedsGuestVerifiedCachePreflight)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-host-manifest-" + LanRelaunchToken::generate());
	const fs::path shared = directory / "host" / "lan-mod-shares";
	const fs::path guestData = directory / "guest";
	ASSERT_TRUE(fs::create_directories(shared));
	{
		std::ofstream archive(shared / "hostmod.zip", std::ios::binary);
		archive << "abc";
	}
	{
		std::ofstream archive(shared / "disabled.zip", std::ios::binary);
		archive << "other";
	}

	ModCompatibilityInfo activeMods;
	ModVerificationInfo root;
	root.name = "Host Mod";
	activeMods.emplace("hostmod", root);
	ModVerificationInfo child;
	child.parent = "hostmod";
	activeMods.emplace("hostmod.units", child);

	const auto manifest = ModVerificationInfo::buildHostArchiveManifest(activeMods, directory / "host");
	ASSERT_EQ(manifest.size(), 1);
	const auto & offered = manifest.at("hostmod");
	EXPECT_EQ(offered.sha256, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	EXPECT_EQ(offered.bytes, 3);

	// VCMI may announce enabled child mods but omit the parent root. The same
	// explicitly shared root archive must remain visible to the lobby preview
	// and downloadable through the actual host transfer reader.
	const ModCompatibilityInfo submodOnly = {{"hostmod.units", child}};
	const auto submodManifest = ModVerificationInfo::buildHostArchiveManifest(submodOnly, directory / "host");
	ASSERT_EQ(submodManifest.size(), 1);
	EXPECT_EQ(submodManifest.at("hostmod").sha256, offered.sha256);
	const auto transfer = LanHostArchiveTransfer::open(submodOnly, directory / "host", "hostmod", offered.sha256);
	ASSERT_NE(transfer, nullptr);
	const auto chunk = transfer->next("hostmod", offered.sha256, 0);
	ASSERT_TRUE(chunk);
	EXPECT_EQ(chunk->data, "abc");
	EXPECT_EQ(chunk->totalBytes, 3);
	EXPECT_TRUE(transfer->complete());
	// Prefix lookalikes are not active members of the requested root.
	EXPECT_EQ(LanHostArchiveTransfer::open({{"hostmodextra.units", child}},
		directory / "host", "hostmod", offered.sha256), nullptr);

	const ModListVerificationStatus missing = {{"hostmod", ModVerificationStatus::NOT_INSTALLED}};
	const ModListVerificationStatus previewStatuses = {
		{"hostmod", ModVerificationStatus::NOT_INSTALLED},
		{"hostmod.units", ModVerificationStatus::NOT_INSTALLED},
		{"unknown", ModVerificationStatus::NOT_INSTALLED},
		{"disabled", ModVerificationStatus::DISABLED}
	};
	const auto availabilityBefore = ModVerificationInfo::inspectHostArchiveAvailability(previewStatuses, manifest, guestData);
	ASSERT_EQ(availabilityBefore.size(), 2); // root and submod share one package
	EXPECT_EQ(availabilityBefore.at("hostmod"), LanArchivePreviewState::OFFERED_BY_HOST);
	EXPECT_EQ(availabilityBefore.at("unknown"), LanArchivePreviewState::UNAVAILABLE);
	EXPECT_FALSE(availabilityBefore.contains("disabled"));
	EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availabilityBefore, manifest), 3);

	const ModArchiveHashes hashes = {{"hostmod", offered.sha256}};
	const auto before = ModVerificationInfo::buildSyncPlanFromPersistentCache(missing, hashes, guestData);
	EXPECT_TRUE(before.downloadOrUpdate.contains("hostmod"));
	ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(guestData, "hostmod", offered.sha256, shared / "hostmod.zip").has_value());
	const auto availabilityAfter = ModVerificationInfo::inspectHostArchiveAvailability(previewStatuses, manifest, guestData);
	EXPECT_EQ(availabilityAfter.at("hostmod"), LanArchivePreviewState::VERIFIED_IN_CACHE);
	EXPECT_EQ(availabilityAfter.at("unknown"), LanArchivePreviewState::UNAVAILABLE);
	EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availabilityAfter, manifest), 0);
	const auto after = ModVerificationInfo::buildSyncPlanFromPersistentCache(missing, hashes, guestData);
	EXPECT_TRUE(after.downloadOrUpdate.empty());
	EXPECT_EQ(after.reuseCachedArchive, std::set<TModID>({"hostmod"}));

	std::error_code error;
	fs::remove_all(directory, error);
}

TEST(LanModSyncTest, InstalledOnlyHostPlanChangesTemporaryPresetAndRestoresAllPersonalSettings)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["mods"].Vector().emplace_back("personalmod");
	config["presets"]["personal"]["settings"]["personalmod"]["variants"].Bool() = true;
	config["presets"]["personal"]["settings"]["hostmod"]["units"].Bool() = false;
	config["presets"]["personal"]["settings"]["hostmod"]["units.elite"].Bool() = false;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	const ModListVerificationStatus statuses = {
		{"hostmod.units.elite", ModVerificationStatus::DISABLED},
		{"personalmod", ModVerificationStatus::EXCESSIVE},
		{"personalmod.variants", ModVerificationStatus::EXCESSIVE}
	};
	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
	ASSERT_TRUE(plan.has_value());
	LanModSessionState::begin(config);
	LanModSessionState::applyInstalledOnlyPlan(config, *plan);

	const JsonNode & staged = config;
	const auto & temporary = staged["presets"][LanModSessionState::temporaryPresetName()];
	const auto & roots = temporary["mods"].Vector();
	EXPECT_NE(std::find(roots.begin(), roots.end(), JsonNode("hostmod")), roots.end());
	EXPECT_EQ(std::find(roots.begin(), roots.end(), JsonNode("personalmod")), roots.end());
	EXPECT_TRUE(temporary["settings"]["hostmod"]["units"].Bool());
	EXPECT_TRUE(temporary["settings"]["hostmod"]["units.elite"].Bool());
	EXPECT_FALSE(temporary["settings"]["personalmod"]["variants"].Bool());
	EXPECT_EQ(staged["presets"]["personal"]["settings"]["personalmod"]["variants"].Bool(), true);
	EXPECT_EQ(staged["presets"]["other"]["mods"].Vector().size(), 1);

	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, DisabledHostRootDoesNotReactivatePersonalGameplaySubmods)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	auto & personal = config["presets"]["personal"];
	personal["mods"].Vector().emplace_back("vcmi");
	personal["settings"]["hostmod"]["units"].Bool() = true;
	personal["settings"]["hostmod"]["units.elite"].Bool() = false;
	personal["settings"]["hostmod"]["personalrules"].Bool() = true;
	personal["settings"]["hostmod"]["cosmetic"].Bool() = true;
	personal["settings"]["othermod"]["rules"].Bool() = true;
	const auto original = config.toCompactString();

	ModCompatibilityInfo hostMods;
	hostMods.emplace("hostmod.units.elite", ModVerificationInfo{});
	ModListVerificationStatus statuses{{"hostmod.units.elite", ModVerificationStatus::DISABLED}};
	ModVerificationInfo::addLatentLanSubmodMismatches(statuses, hostMods,
		{"hostmod.units", "hostmod.personalrules", "othermod.rules"});
	EXPECT_EQ(statuses.count("hostmod.units"), 0); // Required ancestor.
	EXPECT_EQ(statuses.count("othermod.rules"), 0); // Root remains inactive.
	ASSERT_EQ(statuses.count("hostmod.personalrules"), 1);
	EXPECT_EQ(statuses.at("hostmod.personalrules"), ModVerificationStatus::EXCESSIVE);

	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
	ASSERT_TRUE(plan.has_value());
	LanModSessionState::begin(config);
	LanModSessionState::applyInstalledOnlyPlan(config, *plan);
	const JsonNode & staged = config;
	const auto & temporary = staged["presets"][LanModSessionState::temporaryPresetName()];
	EXPECT_TRUE(vstd::contains(temporary["mods"].Vector(), JsonNode("hostmod")));
	EXPECT_TRUE(temporary["settings"]["hostmod"]["units"].Bool());
	EXPECT_TRUE(temporary["settings"]["hostmod"]["units.elite"].Bool());
	EXPECT_FALSE(temporary["settings"]["hostmod"]["personalrules"].Bool());
	EXPECT_TRUE(temporary["settings"]["hostmod"]["cosmetic"].Bool());
	EXPECT_TRUE(temporary["settings"]["othermod"]["rules"].Bool());
	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, StagedHostRootUsesExplicitSubmodsInsteadOfPersonalFlagsAndDefaults)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	auto & personal = config["presets"]["personal"];
	personal["mods"].Vector().emplace_back("vcmi");
	personal["settings"]["hostmod"]["extra"].Bool() = true;
	personal["settings"]["hostmod"]["units"].Bool() = false;
	personal["settings"]["localmod"]["rules"].Bool() = true;
	const auto original = config.toCompactString();
	const ModListVerificationStatus statuses{{"hostmod.units.elite", ModVerificationStatus::DISABLED}};
	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
	ASSERT_TRUE(plan);
	LanModSessionState::begin(config);
	LanModSessionState::applyStagedPlan(config, *plan, {{"hostmod", std::string(64, 'a')}});
	const JsonNode & temporary = static_cast<const JsonNode &>(config)["presets"][LanModSessionState::temporaryPresetName()];
	EXPECT_TRUE(vstd::contains(temporary["mods"].Vector(), JsonNode("hostmod")));
	EXPECT_TRUE(temporary["settings"]["hostmod"]["units"].Bool());
	EXPECT_TRUE(temporary["settings"]["hostmod"]["units.elite"].Bool());
	EXPECT_TRUE(temporary["settings"]["hostmod"]["extra"].isNull());
	EXPECT_TRUE(temporary["settings"]["localmod"]["rules"].Bool());
	EXPECT_FALSE(LanModSessionState::allowAutomaticSubmod(config, "hostmod", true, false));
	EXPECT_FALSE(LanModSessionState::allowAutomaticSubmod(config, "hostmod", true, true));
	EXPECT_FALSE(LanModSessionState::allowAutomaticSubmod(config, "localmod", true, true));
	EXPECT_TRUE(LanModSessionState::allowAutomaticSubmod(config, "hostmod", false, false));
	EXPECT_TRUE(LanModSessionState::allowAutomaticSubmod(config, "localmod", true, false));
	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
	EXPECT_TRUE(LanModSessionState::allowAutomaticSubmod(config, "hostmod", true, true));
}

TEST(LanModSyncTest, LanRejoinRestoresSelectedEndpointAndPreservesPersonalPreset)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["personalmod"]["submod"].Bool() = true;
	const auto original = config.toCompactString();

	LanModSessionState::begin(config);
	const LanRejoinTarget selected{"192.168.1.42", 3030, true, {"Alice", "Bob"}, true, std::string(64, 'b')};
	LanModSessionState::setRejoinTarget(config, selected);
	const std::string token(64, 'a');
	LanModSessionState::prepareControlledRelaunch(config, token);

	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, token), LanSessionStartupAction::RESUMED);
	const auto resumed = LanModSessionState::getRejoinTarget(config);
	ASSERT_TRUE(resumed.has_value());
	EXPECT_EQ(resumed->hostname, selected.hostname);
	EXPECT_EQ(resumed->port, selected.port);
	EXPECT_TRUE(resumed->previewCapability);
	EXPECT_EQ(resumed->playerNames, selected.playerNames);
	EXPECT_TRUE(resumed->loadGame);
	EXPECT_EQ(resumed->approvedHostModsSha256, selected.approvedHostModsSha256);

	// Sessions saved by earlier clients contain only the host endpoint and capability.
	JsonNode legacy = config;
	legacy["lanSession"]["rejoin"].Struct().erase("playerNames");
	legacy["lanSession"]["rejoin"].Struct().erase("loadGame");
	legacy["lanSession"]["rejoin"].Struct().erase("approvedHostModsSha256");
	const auto oldTarget = LanModSessionState::getRejoinTarget(legacy);
	ASSERT_TRUE(oldTarget.has_value());
	EXPECT_TRUE(oldTarget->playerNames.empty());
	EXPECT_FALSE(oldTarget->loadGame);
	EXPECT_TRUE(oldTarget->approvedHostModsSha256.empty());
	EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(config));

	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_FALSE(LanModSessionState::getRejoinTarget(config).has_value());
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, InstalledOnlyApprovalSurvivesControlledRelaunchWithoutAuthorizingArchives)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	const auto original = config.toCompactString();
	LanModSessionState::begin(config);
	const LanRejoinTarget selected{"192.168.1.42", 3030, true, {"Guest"}, false, std::string(64, 'b'), true};
	LanModSessionState::setRejoinTarget(config, selected);
	const std::string token(64, 'a');
	LanModSessionState::prepareControlledRelaunch(config, token);
	ASSERT_EQ(LanModSessionState::recoverOnStartup(config, token), LanSessionStartupAction::RESUMED);
	const auto resumed = LanModSessionState::getRejoinTarget(config);
	ASSERT_TRUE(resumed.has_value());
	EXPECT_TRUE(resumed->installedOnlyApproval);
	EXPECT_EQ(resumed->approvedHostModsSha256, selected.approvedHostModsSha256);
	JsonNode staged = config;
	staged["lanSession"]["stagedMods"]["hostmod"].String() = std::string(64, 'c');
	EXPECT_FALSE(LanModSessionState::getRejoinTarget(staged).has_value());
	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, ApprovedHostModListDetectsChangesBeforeAutomaticRejoin)
{
	ModCompatibilityInfo hostMods;
	ModVerificationInfo first;
	first.version = CModVersion::fromString("1.0");
	first.impactsGameplay = true;
	hostMods["lan-ci-fixture"] = first;
	const auto approved = ModVerificationInfo::fingerprintHostMods(hostMods);
	EXPECT_EQ(approved.size(), 64U);
	EXPECT_EQ(approved, ModVerificationInfo::fingerprintHostMods(hostMods));
	ModVerificationInfo second = first;
	second.version = CModVersion::fromString("1.1");
	hostMods["lan-ci-fixture"] = second;
	EXPECT_NE(approved, ModVerificationInfo::fingerprintHostMods(hostMods));
	hostMods["lan-ci-fixture"] = first;
	hostMods["another-gameplay-mod"] = first;
	EXPECT_NE(approved, ModVerificationInfo::fingerprintHostMods(hostMods));
}

TEST(LanModSyncTest, ApprovedLanRejoinRejectsChangedHostArchiveWithoutModVersionChange)
{
	ModCompatibilityInfo hostMods;
	ModVerificationInfo gameplayMod;
	gameplayMod.version = CModVersion::fromString("1.0");
	gameplayMod.impactsGameplay = true;
	hostMods["lan-ci-fixture"] = gameplayMod;
	ModArchiveManifest archives;
	archives.emplace("lan-ci-fixture", ModArchiveManifestEntry{std::string(64, 'a'), 42});
	const auto approved = ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives);
	EXPECT_EQ(approved.size(), 64U);
	EXPECT_EQ(approved, ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives));
	EXPECT_NE(approved, ModVerificationInfo::fingerprintLanHostOffer(hostMods, {}));
	EXPECT_NE(approved, ModVerificationInfo::fingerprintHostMods(hostMods));

	// The advertised gameplay mod is unchanged, but the archive offered by the
	// real host has been replaced while the guest is restarting to activate it.
	archives.at("lan-ci-fixture").sha256 = std::string(64, 'b');
	EXPECT_NE(approved, ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives));
	archives.at("lan-ci-fixture").sha256 = std::string(64, 'a');
	archives.at("lan-ci-fixture").bytes = 43;
	EXPECT_NE(approved, ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives));
	archives.at("lan-ci-fixture").bytes = 42;

	gameplayMod.version = CModVersion::fromString("1.1");
	hostMods["lan-ci-fixture"] = gameplayMod;
	EXPECT_NE(approved, ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives));
}

TEST(LanModSyncTest, AutomaticLanRejoinRequiresTheOriginalOneShotToken)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hostmod"]["units"].Bool() = false;
	const auto original = config.toCompactString();

	LanModSessionState::begin(config);
	LanModSessionState::setRejoinTarget(config, {"192.168.1.42", 3030, true});
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, 'a'));
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, std::string(64, 'b')), LanSessionStartupAction::RESTORED);
	EXPECT_FALSE(LanModSessionState::getRejoinTarget(config).has_value());
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, CancellingRejoinedLobbyRestoresOriginalModsAndSubmods)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["mods"].Vector().emplace_back("personalmod");
	config["presets"]["personal"]["settings"]["personalmod"]["variants"].Bool() = true;
	config["presets"]["personal"]["settings"]["hostmod"]["units"].Bool() = false;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const auto original = config.toCompactString();

	ModSyncPlan plan;
	plan.activate.insert("hostmod.units");
	plan.deactivate.insert("personalmod");
	LanModSessionState::begin(config);
	LanModSessionState::applyInstalledOnlyPlan(config, plan);
	LanModSessionState::setRejoinTarget(config, {"192.168.1.42", 3030, true});
	const std::string token(64, 'a');
	LanModSessionState::prepareControlledRelaunch(config, token);

	ASSERT_EQ(LanModSessionState::recoverOnStartup(config, token), LanSessionStartupAction::RESUMED);
	EXPECT_TRUE(LanModSessionState::getRejoinTarget(config).has_value());
	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_FALSE(LanModSessionState::getRejoinTarget(config).has_value());
	EXPECT_FALSE(LanModSessionState::shouldRestoreOnShutdown(config));
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, LanRejoinRejectsInvalidHostOrPortWithoutModifyingSession)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);
	const auto snapshot = config.toCompactString();

	EXPECT_THROW(LanModSessionState::setRejoinTarget(config, {"host\nother", 3030, true}), std::invalid_argument);
	EXPECT_THROW(LanModSessionState::setRejoinTarget(config, {"192.168.1.42", 0, true}), std::invalid_argument);
	EXPECT_EQ(config.toCompactString(), snapshot);
	EXPECT_FALSE(LanModSessionState::getRejoinTarget(config).has_value());
}

TEST(LanModSyncTest, InstalledOnlyPlanRefusesArchiveWorkWithoutModifyingSession)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);
	const std::string snapshot = config.toCompactString();

	ModSyncPlan plan;
	plan.downloadOrUpdate.insert("newmod");
	EXPECT_THROW(LanModSessionState::applyInstalledOnlyPlan(config, plan), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), snapshot);
}

TEST(LanModSyncTest, LanPreviewPlansInstalledDisabledModsWithoutArchiveTransfer)
{
	const ModListVerificationStatus statuses = {
		{"hostmod", ModVerificationStatus::DISABLED},
		{"personalmod", ModVerificationStatus::EXCESSIVE},
		{"matchingmod", ModVerificationStatus::FULL_MATCH}
	};
	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
	ASSERT_TRUE(plan.has_value());
	EXPECT_EQ(plan->activate.size(), 1);
	EXPECT_TRUE(plan->activate.contains("hostmod"));
	EXPECT_EQ(plan->deactivate.size(), 1);
	EXPECT_TRUE(plan->deactivate.contains("personalmod"));
	EXPECT_TRUE(plan->downloadOrUpdate.empty());
	EXPECT_TRUE(plan->reuseCachedArchive.empty());
	EXPECT_TRUE(plan->requiresChanges());
}

TEST(LanModSyncTest, LanJoinPreparationDoesNotChangeWhenLocalCompatibilityChanges)
{
	ModListVerificationStatus statuses = {{"hostmod", ModVerificationStatus::FULL_MATCH}};
	EXPECT_TRUE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::DIRECT));
	EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::INSTALLED_ONLY));
	EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::CACHED_ARCHIVES));

	statuses.at("hostmod") = ModVerificationStatus::DISABLED;
	EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::DIRECT));
	EXPECT_TRUE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::INSTALLED_ONLY));
	EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::CACHED_ARCHIVES));

	statuses.at("hostmod") = ModVerificationStatus::VERSION_MISMATCH;
	EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::DIRECT));
	EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::INSTALLED_ONLY));
	EXPECT_TRUE(ModVerificationInfo::matchesLanJoinPreparation(statuses, LanJoinPreparation::CACHED_ARCHIVES));
}

TEST(LanModSyncTest, LanPreviewDoesNotOfferLocalOnlyPlanForMissingOrMismatchedMods)
{
	EXPECT_FALSE(ModVerificationInfo::buildInstalledOnlyPlan({
		{"missingmod", ModVerificationStatus::NOT_INSTALLED},
		{"alreadyhere", ModVerificationStatus::DISABLED}
	}).has_value());
	EXPECT_FALSE(ModVerificationInfo::buildInstalledOnlyPlan({
		{"differentversion", ModVerificationStatus::VERSION_MISMATCH}
	}).has_value());
	EXPECT_FALSE(ModVerificationInfo::buildInstalledOnlyPlan({
		{"../unsafe", ModVerificationStatus::DISABLED}
	}).has_value());
}

TEST(LanModSyncTest, InstalledOnlyLanPlanRequiresResolverToPreserveEveryGameplayMod)
{
	ModCompatibilityInfo hostMods;
	ModVerificationInfo root;
	root.impactsGameplay = true;
	hostMods.emplace("hostmod", root);
	ModVerificationInfo child;
	child.parent = "hostmod";
	child.impactsGameplay = true;
	hostMods.emplace("hostmod.units", child);
	ModVerificationInfo cosmetic;
	cosmetic.impactsGameplay = false;
	hostMods.emplace("cosmetic", cosmetic);

	ModSyncPlan plan;
	plan.activate.insert("hostmod.units");
	plan.deactivate.insert("personalmod");
	EXPECT_TRUE(plan.matchesResolvedHostMods(hostMods, {"vcmi", "hostmod", "hostmod.units"}));
	EXPECT_FALSE(plan.matchesResolvedHostMods(hostMods, {"vcmi", "hostmod"}));
	EXPECT_FALSE(plan.matchesResolvedHostMods(hostMods, {"vcmi", "hostmod.units"}));
	EXPECT_FALSE(plan.matchesResolvedHostMods(hostMods, {"vcmi", "hostmod", "hostmod.units", "personalmod"}));
}

TEST(LanModSyncTest, LanDiscoveryNegotiatesOptionalPreviewWithoutChangingLegacyPackets)
{
	EXPECT_EQ(LanModDiscovery::replyForProbe(LanModDiscovery::legacyProbe, 3030), "VCMI_SERVER:3030");
	EXPECT_EQ(LanModDiscovery::replyForProbe(LanModDiscovery::previewProbe, 3030),
		"VCMI_SERVER:3030;lanModSync=preview");
	EXPECT_TRUE(LanModDiscovery::replyForProbe("UNKNOWN_PROBE", 3030).empty());

	const auto oldHost = LanModDiscovery::parseReply("VCMI_SERVER:3030");
	ASSERT_TRUE(oldHost.has_value());
	EXPECT_EQ(oldHost->port, 3030);
	EXPECT_FALSE(oldHost->supportsModPreview);

	const auto newHost = LanModDiscovery::parseReply("VCMI_SERVER:3030;lanModSync=preview");
	ASSERT_TRUE(newHost.has_value());
	EXPECT_EQ(newHost->port, 3030);
	EXPECT_TRUE(newHost->supportsModPreview);

	const auto futureHost = LanModDiscovery::parseReply("VCMI_SERVER:3030;otherFeature=v2");
	ASSERT_TRUE(futureHost.has_value());
	EXPECT_FALSE(futureHost->supportsModPreview);
}

TEST(LanModSyncTest, LanDiscoveryKeepsUpgradedPreviewCapabilityAcrossLegacyReplies)
{
	const auto legacy = LanModDiscovery::parseReply("VCMI_SERVER:3030");
	const auto upgraded = LanModDiscovery::parseReply("VCMI_SERVER:3030;lanModSync=preview");
	ASSERT_TRUE(legacy.has_value());
	ASSERT_TRUE(upgraded.has_value());

	bool selectedPreview = legacy->supportsModPreview;
	EXPECT_FALSE(selectedPreview);
	selectedPreview = LanModDiscovery::retainPreviewCapability(selectedPreview, upgraded->supportsModPreview);
	EXPECT_TRUE(selectedPreview);
	selectedPreview = LanModDiscovery::retainPreviewCapability(selectedPreview, legacy->supportsModPreview);
	EXPECT_TRUE(selectedPreview);
}

TEST(LanModSyncTest, LanDiscoveryRejectsMalformedPortWithoutDroppingLegacyCapability)
{
	for(const auto & invalid : {"VCMI_SERVER:", "VCMI_SERVER:0", "VCMI_SERVER:65536",
		"VCMI_SERVER:-1", "VCMI_SERVER:3030oops", "NOT_VCMI_SERVER:3030"})
		EXPECT_FALSE(LanModDiscovery::parseReply(invalid).has_value()) << invalid;
	EXPECT_TRUE(LanModDiscovery::replyForProbe(LanModDiscovery::previewProbe, 0).empty());
}

TEST(LanModSyncTest, DirectLanPreviewUsesSameEndpointValidationAsDiscovery)
{
	for(const auto & invalid : {"", "0", "65536", "99999999999999999999", "-1", "+3030", "3030oops", " 3030", "3030 ", "3030;lanModSync=preview"})
		EXPECT_FALSE(LanModDiscovery::parsePort(invalid).has_value()) << invalid;
	for(const auto & portText : {"1", "3030", "65535"})
	{
		const auto direct = LanModDiscovery::parsePort(portText);
		const auto discovery = LanModDiscovery::parseReply(std::string("VCMI_SERVER:") + portText);
		ASSERT_TRUE(direct);
		ASSERT_TRUE(discovery);
		EXPECT_EQ(*direct, discovery->port);
	}
	for(const auto & invalid : {"", " ", "127.0.0.1 ", "host\n", "my host"})
		EXPECT_FALSE(LanModDiscovery::isValidRemoteHostText(invalid)) << invalid;
	EXPECT_TRUE(LanModDiscovery::isValidRemoteHostText("127.0.0.1"));
	EXPECT_TRUE(LanModDiscovery::isValidRemoteHostText("host.local"));
}

TEST(LanModSyncTest, GameplayChecksumIgnoresTranslationsButDetectsChangedDefinitions)
{
	JsonNode content;
	content["creatures"]["test"]["attack"].Integer() = 3;
	content["translations"]["test.name"].String() = "First language";
	JsonNode config;
	config["version"].String() = "1.0.0";
	config["settings"]["test"].Bool() = true;
	const auto checksumFor = [&](std::vector<std::string> types)
	{
		const ModDescription mod("test", config, JsonNode());
		return CModHandler::calculateLanGameplayChecksum(content, std::move(types), mod);
	};
	const auto checksum = checksumFor({"creatures", "artifacts"});
	EXPECT_NE(checksum, 0u);
	content["translations"]["test.name"].String() = "Other language";
	EXPECT_EQ(checksum, checksumFor({"artifacts", "creatures"}));
	content["creatures"]["test"]["attack"].Integer() = 4;
	EXPECT_NE(checksum, checksumFor({"creatures", "artifacts"}));
	content["creatures"]["test"]["attack"].Integer() = 3;
	config["settings"]["test"].Bool() = false;
	EXPECT_NE(checksum, checksumFor({"creatures", "artifacts"}));
}

TEST(LanModSyncTest, GameplayChecksumDetectsChangedResolverRulesAtSameVersion)
{
	JsonNode content;
	content["creatures"]["test"]["attack"].Integer() = 3;
	JsonNode config;
	config["version"].String() = "1.0.0";
	config["depends"].Vector().emplace_back("alpha");
	config["depends"].Vector().emplace_back("beta");
	config["softDepends"].Vector().emplace_back("patch");
	const auto checksumFor = [&]()
	{
		const ModDescription mod("test", config, JsonNode());
		return CModHandler::calculateLanGameplayChecksum(content, {"creatures"}, mod);
	};
	const auto checksum = checksumFor();
	std::reverse(config["depends"].Vector().begin(), config["depends"].Vector().end());
	config["depends"].Vector().front().String() = "BETA";
	EXPECT_EQ(checksum, checksumFor());
	config["softDepends"].Vector().clear();
	EXPECT_NE(checksum, checksumFor());
	config["softDepends"].Vector().emplace_back("patch");
	config["conflicts"].Vector().emplace_back("other");
	EXPECT_NE(checksum, checksumFor());
	config["conflicts"].Vector().clear();
	config["depends"].Vector().pop_back();
	EXPECT_NE(checksum, checksumFor());
}

TEST(LanModSyncTest, NegotiatedPreviewRejectsSameVersionChangedGameplayContent)
{
	for(const auto & modId : LIBRARY->modh->getActiveMods())
	{
		if(modId == ModScope::scopeBuiltin())
			continue;
		auto hostMod = LIBRARY->modh->getLanModVerificationInfo(modId);
		ASSERT_NE(hostMod.checksum, 0u);
		hostMod.impactsGameplay = true;
		EXPECT_EQ(LIBRARY->modh->verifyLanModList({{modId, hostMod}}).at(modId), ModVerificationStatus::FULL_MATCH);
		hostMod.checksum = hostMod.checksum == 1u ? 2u : 1u;
		EXPECT_EQ(LIBRARY->modh->verifyLanModList({{modId, hostMod}}).at(modId), ModVerificationStatus::VERSION_MISMATCH);
		hostMod.checksum = 0;
		EXPECT_EQ(LIBRARY->modh->verifyLanModList({{modId, hostMod}}).at(modId), ModVerificationStatus::FULL_MATCH);
		return;
	}
	GTEST_SKIP() << "Test environment has no active non-builtin mod";
}

TEST(LanModSyncTest, InactiveInstalledModWithDifferentVersionRequiresUpdate)
{
	const auto & active = LIBRARY->modh->getActiveMods();
	for(const auto & modId : LIBRARY->modh->getAllMods())
	{
		if(modId == ModScope::scopeBuiltin() || std::find(active.begin(), active.end(), modId) != active.end())
			continue;

		const CModVersion localVersion = LIBRARY->modh->getModInfo(modId).getVersion();
		ModVerificationInfo hostMod;
		hostMod.impactsGameplay = true;
		hostMod.version = CModVersion(localVersion.major == 0 ? 1 : 0, localVersion.minor, localVersion.patch);

		const auto mismatch = ModVerificationInfo::verifyListAgainstLocalMods({{modId, hostMod}});
		ASSERT_TRUE(mismatch.contains(modId));
		EXPECT_EQ(mismatch.at(modId), ModVerificationStatus::VERSION_MISMATCH);

		hostMod.version = localVersion;
		const auto matching = ModVerificationInfo::verifyListAgainstLocalMods({{modId, hostMod}});
		ASSERT_TRUE(matching.contains(modId));
		EXPECT_EQ(matching.at(modId), ModVerificationStatus::DISABLED);
		return;
	}

	GTEST_SKIP() << "Test environment has no installed inactive mod";
}

TEST(LanModSyncTest, PlansMissingDisabledAndExcessModsWithoutUninstall)
{
	const ModListVerificationStatus states = {
		{"hota", ModVerificationStatus::NOT_INSTALLED},
		{"courtyard", ModVerificationStatus::DISABLED},
		{"tides-of-war", ModVerificationStatus::EXCESSIVE},
		{"core", ModVerificationStatus::EXCESSIVE}
	};

	const auto plan = ModVerificationInfo::buildSyncPlan(states, {{"hota", std::string(64, 'a')}}, {});

	EXPECT_TRUE(plan.requiresChanges());
	EXPECT_EQ(plan.downloadOrUpdate, std::set<TModID>({"hota"}));
	EXPECT_EQ(plan.activate, (std::set<TModID>{"hota", "courtyard"}));
	EXPECT_EQ(plan.deactivate, std::set<TModID>({"tides-of-war"}));
	EXPECT_TRUE(plan.reuseCachedArchive.empty());
}

TEST(LanModSyncTest, ReusesPreviouslyDownloadedMatchingArchive)
{
	const std::string hash(64, 'a');
	const ModListVerificationStatus states = {
		{"hota", ModVerificationStatus::NOT_INSTALLED},
		{"hota.units", ModVerificationStatus::VERSION_MISMATCH}
	};

	const auto plan = ModVerificationInfo::buildSyncPlan(states, {{"hota", hash}}, {{"hota", hash}});

	EXPECT_TRUE(plan.downloadOrUpdate.empty());
	EXPECT_EQ(plan.reuseCachedArchive, std::set<TModID>({"hota"}));
	EXPECT_EQ(plan.activate, (std::set<TModID>{"hota", "hota.units"}));
}

TEST(LanModSyncTest, RequiredSubmodKeepsParentActiveWhenStatusListIsIncomplete)
{
	const std::string hash(64, 'b');
	const ModListVerificationStatus states = {
		{"hota", ModVerificationStatus::EXCESSIVE},
		{"hota.units", ModVerificationStatus::VERSION_MISMATCH},
		{"hota.sounds", ModVerificationStatus::EXCESSIVE},
		{"extra", ModVerificationStatus::EXCESSIVE}
	};

	const auto plan = ModVerificationInfo::buildSyncPlan(states, {{"hota", hash}}, {{"hota", hash}});

	EXPECT_TRUE(plan.downloadOrUpdate.empty());
	EXPECT_EQ(plan.reuseCachedArchive, std::set<TModID>({"hota"}));
	EXPECT_EQ(plan.activate, (std::set<TModID>{"hota", "hota.units"}));
	EXPECT_EQ(plan.deactivate, (std::set<TModID>{"extra", "hota.sounds"}));
}

TEST(LanModSyncTest, NestedSubmodsKeepAllAncestorsAvailable)
{
	const std::string hash(64, 'b');
	const ModListVerificationStatus states = {
		{"hota", ModVerificationStatus::EXCESSIVE},
		{"hota.units", ModVerificationStatus::EXCESSIVE},
		{"hota.units.elite", ModVerificationStatus::VERSION_MISMATCH},
		{"hota.music", ModVerificationStatus::EXCESSIVE},
		{"hota.music.tracks", ModVerificationStatus::FULL_MATCH},
		{"extra", ModVerificationStatus::EXCESSIVE}
	};

	const auto plan = ModVerificationInfo::buildSyncPlan(states, {{"hota", hash}}, {{"hota", hash}});

	EXPECT_TRUE(plan.downloadOrUpdate.empty());
	EXPECT_EQ(plan.reuseCachedArchive, std::set<TModID>({"hota"}));
	EXPECT_EQ(plan.activate, (std::set<TModID>{"hota", "hota.units", "hota.units.elite"}));
	EXPECT_EQ(plan.deactivate, std::set<TModID>({"extra"}));
}

TEST(LanModSyncTest, DownloadsChangedArchiveInsteadOfReusingStaleCache)
{
	const ModListVerificationStatus states = {{"hota", ModVerificationStatus::VERSION_MISMATCH}};
	const auto plan = ModVerificationInfo::buildSyncPlan(
		states, {{"hota", std::string(64, 'a')}}, {{"hota", std::string(64, 'b')}});

	EXPECT_EQ(plan.downloadOrUpdate, std::set<TModID>({"hota"}));
	EXPECT_TRUE(plan.reuseCachedArchive.empty());
}

TEST(LanModSyncTest, RejectsMalformedMatchingCachedArchiveDigests)
{
	const ModListVerificationStatus states = {{"hota", ModVerificationStatus::NOT_INSTALLED}};
	const std::vector<std::string> invalidDigests = {
		"identical-version-label",
		std::string(63, 'a'),
		std::string(64, 'g'),
		"sha256:" + std::string(64, 'a')
	};

	for(const auto & digest : invalidDigests)
	{
		EXPECT_FALSE(ModArchiveDigest::sameSha256(digest, digest));
		const ModArchiveHashes invalidManifest = {{"hota", digest}};
		EXPECT_THROW(ModVerificationInfo::buildSyncPlan(states, invalidManifest, invalidManifest), std::runtime_error);
	}
}

TEST(LanModSyncTest, RejectsMissingHostManifestDigestForRequiredArchive)
{
	const ModListVerificationStatus states = {{"hota.units", ModVerificationStatus::NOT_INSTALLED}};
	const ModArchiveHashes unrelatedManifest = {{"other", std::string(64, 'a')}};

	EXPECT_THROW(ModVerificationInfo::buildSyncPlan(states, {}, {}), std::runtime_error);
	EXPECT_THROW(ModVerificationInfo::buildSyncPlan(states, unrelatedManifest, {}), std::runtime_error);
}

TEST(LanModSyncTest, RejectsUnsafeModIdsBeforePlanningTransfersOrPresetChanges)
{
	const std::vector<TModID> unsafeIds = {
		"", ".hota", "hota.", "hota..units", "../hota",
		"hota/units", "hota\\units", "C:payload",
		"hota\nunits", "hota?units", "hota|units",
		std::string("hota\0units", 10),
		"CON", "prn", "Aux", "NUL", "com1", "COM9", "lpt1", "LPT9",
		"conin$", "CONOUT$", "clock$",
		"hota.CON.units", "hota.units.PrN", "hota.com4.elite",
		"hota ", "hota.units ", "hota .units",
		"HotA", "hota.Units", "hota.ABC"
	};
	const std::vector<ModVerificationStatus> states = {
		ModVerificationStatus::NOT_INSTALLED,
		ModVerificationStatus::VERSION_MISMATCH,
		ModVerificationStatus::DISABLED,
		ModVerificationStatus::EXCESSIVE,
		ModVerificationStatus::FULL_MATCH
	};

	for(const auto & modId : unsafeIds)
	{
		for(const auto status : states)
		{
			SCOPED_TRACE(modId);
			const ModListVerificationStatus list = {{modId, status}};
			const ModArchiveHashes manifest = {{modId, std::string(64, 'a')}};
			try
			{
				ModVerificationInfo::buildSyncPlan(list, manifest, {});
				FAIL() << "Unsafe LAN mod ID was accepted";
			}
			catch(const std::runtime_error & e)
			{
				EXPECT_STREQ(e.what(), "LAN mod compatibility list contains unsafe mod ID");
			}
		}
	}
}

TEST(LanModSyncTest, RejectsUnknownCompatibilityStatusInsteadOfSilentlyTreatingItAsCompatible)
{
	const ModListVerificationStatus statuses = {{"hota", static_cast<ModVerificationStatus>(999)}};
	try
	{
		ModVerificationInfo::buildSyncPlan(statuses, {}, {});
		FAIL() << "An unknown LAN compatibility status must fail closed";
	}
	catch(const std::runtime_error & e)
	{
		EXPECT_STREQ(e.what(), "LAN mod compatibility list contains unknown mod status");
	}
}

TEST(LanModSyncTest, KeepsPortableNamesThatOnlyResembleWindowsDevices)
{
	const ModListVerificationStatus states = {
		{"conquest", ModVerificationStatus::EXCESSIVE},
		{"com10", ModVerificationStatus::EXCESSIVE},
		{"hota.company", ModVerificationStatus::EXCESSIVE},
		{"hota.lpt10", ModVerificationStatus::EXCESSIVE}
	};
	const auto plan = ModVerificationInfo::buildSyncPlan(states, {}, {});

	EXPECT_EQ(plan.deactivate, (std::set<TModID>{"conquest", "com10", "hota.company", "hota.lpt10"}));
	EXPECT_TRUE(plan.downloadOrUpdate.empty());
}

TEST(LanModSyncTest, CorruptCachedDigestRequiresVerifiedTransfer)
{
	const ModListVerificationStatus states = {{"hota", ModVerificationStatus::VERSION_MISMATCH}};
	const auto plan = ModVerificationInfo::buildSyncPlan(
		states, {{"hota", std::string(64, 'a')}}, {{"hota", std::string(64, 'g')}});

	EXPECT_EQ(plan.downloadOrUpdate, std::set<TModID>({"hota"}));
	EXPECT_TRUE(plan.reuseCachedArchive.empty());
}

TEST(LanModSyncTest, ReusesValidDigestRegardlessOfHexLetterCase)
{
	const std::string expected = std::string(32, 'a') + std::string(32, 'F');
	const std::string cached = std::string(32, 'A') + std::string(32, 'f');
	const ModListVerificationStatus states = {{"hota", ModVerificationStatus::VERSION_MISMATCH}};

	EXPECT_TRUE(ModArchiveDigest::sameSha256(expected, cached));
	const auto plan = ModVerificationInfo::buildSyncPlan(
		states, {{"hota", expected}}, {{"hota", cached}});
	EXPECT_TRUE(plan.downloadOrUpdate.empty());
	EXPECT_EQ(plan.reuseCachedArchive, std::set<TModID>({"hota"}));
	EXPECT_EQ(plan.activate, std::set<TModID>({"hota"}));
}

TEST(LanModSyncTest, ActivatesAlreadyInstalledModWithoutDownloading)
{
	const ModListVerificationStatus states = {{"hota", ModVerificationStatus::DISABLED}};
	const auto plan = ModVerificationInfo::buildSyncPlan(states, {}, {});

	EXPECT_TRUE(plan.downloadOrUpdate.empty());
	EXPECT_TRUE(plan.reuseCachedArchive.empty());
	EXPECT_EQ(plan.activate, std::set<TModID>({"hota"}));
}

TEST(LanModSyncTest, MatchingModsRequireNoChanges)
{
	const ModListVerificationStatus states = {{"hota", ModVerificationStatus::FULL_MATCH}};
	const auto plan = ModVerificationInfo::buildSyncPlan(states, {}, {});
	EXPECT_FALSE(plan.requiresChanges());
}

TEST(LanModSyncTest, RestoresOriginalPresetAndSubmodSelections)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["mods"].Vector().emplace_back("hota");
	config["presets"]["personal"]["settings"]["hota"]["portraits"].Bool() = false;
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = true;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	EXPECT_EQ(config["activePreset"].String(), LanModSessionState::temporaryPresetName());
	EXPECT_EQ(config["presets"]["personal"]["settings"]["hota"]["units"].Bool(), true);

	config["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector().emplace_back("courtyard");
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["hota"]["units"].Bool() = false;

	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
	EXPECT_FALSE(LanModSessionState::restore(config));
}

TEST(LanModSyncTest, PersonalPresetsRemainLockedUntilLanSessionRestoration)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = config.toCompactString();

	EXPECT_NO_THROW(LanModSessionState::requirePersonalPresetUnlocked(config));
	LanModSessionState::begin(config);
	const std::string pending = config.toCompactString();
	EXPECT_THROW(LanModSessionState::requirePersonalPresetUnlocked(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), pending);

	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
	EXPECT_NO_THROW(LanModSessionState::requirePersonalPresetUnlocked(config));
}

TEST(LanModSyncTest, DoesNotOverwriteSnapshotForNestedSession)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);
	const std::string snapshot = config["lanSession"].toCompactString();

	EXPECT_THROW(LanModSessionState::begin(config), std::runtime_error);
	EXPECT_EQ(config["lanSession"].toCompactString(), snapshot);
	EXPECT_TRUE(LanModSessionState::restore(config));
}

TEST(LanModSyncTest, RestoresSnapshotAfterSerializedSessionReload)
{
	JsonNode config;
	config["activePreset"].String() = "my_mods";
	config["presets"]["my_mods"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["my_mods"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["hota"]["units"].Bool() = true;
	const std::string onDisk = config.toCompactString();

	JsonNode recovered(onDisk.data(), onDisk.size(), "LAN session recovery test");
	EXPECT_TRUE(LanModSessionState::restore(recovered));
	EXPECT_EQ(recovered.toCompactString(), original);
}

TEST(LanModSyncTest, RefusesToRestoreIntoUnrelatedActivePreset)
{
	JsonNode config;
	config["activePreset"].String() = "original";
	config["presets"]["original"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);
	config["activePreset"].String() = "different";
	const std::string before = config.toCompactString();

	EXPECT_THROW(LanModSessionState::restore(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), before);
}

#ifndef _WIN32
TEST(LanModSyncTest, InterruptedPosixSyncRetriesWithoutIgnoringPersistentErrors)
{
	int attempts = 0;
	const bool recovered = AtomicModSettings::syncDescriptorWithRetry(17, [&](int descriptor)
	{
		EXPECT_EQ(descriptor, 17);
		++attempts;
		if(attempts <= 2)
		{
			errno = EINTR;
			return -1;
		}
		return 0;
	});
	EXPECT_TRUE(recovered);
	EXPECT_EQ(attempts, 3);

	int failures = 0;
	const bool synced = AtomicModSettings::syncDescriptorWithRetry(19, [&](int)
	{
		++failures;
		errno = EIO;
		return -1;
	});
	EXPECT_FALSE(synced);
	EXPECT_EQ(failures, 1);
}
#endif

TEST(LanModSyncTest, AtomicWritePreservesSettingsWhenReplacementFails)
{
	const auto testDirectory = std::filesystem::temp_directory_path() /
		("vcmi-lan-atomic-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	std::filesystem::create_directory(testDirectory);
	const auto settings = testDirectory / "modSettings.json";

	ASSERT_TRUE(AtomicModSettings::replace(settings, "{\"old\":true}"));
	ASSERT_TRUE(AtomicModSettings::replace(settings, "{\"new\":true}"));
	{
		std::ifstream file(settings, std::ios::binary);
		const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		EXPECT_EQ(content, "{\"new\":true}");
	}
	EXPECT_FALSE(std::filesystem::exists(testDirectory / "modSettings.json.pending"));

	const auto directoryTarget = testDirectory / "do-not-replace";
	std::filesystem::create_directory(directoryTarget);
	EXPECT_THROW(AtomicModSettings::replace(directoryTarget, "unexpected"), std::system_error);
	EXPECT_TRUE(std::filesystem::is_directory(directoryTarget));
	EXPECT_FALSE(std::filesystem::exists(testDirectory / "do-not-replace.pending"));

	// Legacy .pending staging data may belong to an interrupted or parallel writer.
	const auto legacyStage = testDirectory / "modSettings.json.pending";
	std::filesystem::create_directory(legacyStage);
	const auto marker = legacyStage / "keep.txt";
	{
		std::ofstream foreign(marker);
		foreign << "other writer";
	}
	ASSERT_TRUE(AtomicModSettings::replace(settings, "{\"newer\":true}"));
	EXPECT_TRUE(std::filesystem::exists(marker));

	{
		std::ifstream recovered(settings, std::ios::binary);
		const std::string preserved((std::istreambuf_iterator<char>(recovered)), std::istreambuf_iterator<char>());
		EXPECT_EQ(preserved, "{\"newer\":true}");
	}
	for(const auto & entry : std::filesystem::directory_iterator(testDirectory))
	{
		const std::string filename = entry.path().filename().string();
		EXPECT_FALSE(filename.starts_with("modSettings.json.pending.")) << entry.path();
		EXPECT_FALSE(filename.starts_with("do-not-replace.pending.")) << entry.path();
	}

	std::filesystem::remove_all(testDirectory);
}

TEST(LanModSyncTest, IndependentLanRecoveryBackupSurvivesTemporaryPresetChanges)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	personal["presets"]["personal"]["settings"]["hota"]["music"].Bool() = true;
	personal["presets"]["another"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = personal.toCompactString();
	ASSERT_TRUE(AtomicModSettings::replace(settings, original));

	// A journal write failure must leave the original settings intact.
	ASSERT_TRUE(fs::create_directory(backup));
	EXPECT_THROW(LanModRecoveryJournal::persist(settings, original), std::system_error);
	{
		std::ifstream input(settings, std::ios::binary);
		EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), original);
	}
	ASSERT_TRUE(fs::remove(backup));

	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));
	LanModSessionState::begin(personal);
	ASSERT_TRUE(AtomicModSettings::replace(settings, personal.toCompactString()));
	personal["presets"][LanModSessionState::temporaryPresetName()]["settings"]["hota"]["units"].Bool() = true;
	ASSERT_TRUE(AtomicModSettings::replace(settings, personal.toCompactString()));
	{
		std::ifstream input(backup, std::ios::binary);
		EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), original);
	}

	ASSERT_TRUE(LanModSessionState::restore(personal));
	ASSERT_TRUE(AtomicModSettings::replace(settings, personal.toCompactString()));
	EXPECT_TRUE(LanModRecoveryJournal::discard(settings));
	EXPECT_FALSE(fs::exists(backup));
	EXPECT_EQ(personal.toCompactString(), original);

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, ExistingIndependentLanRecoveryBackupCannotBeClobbered)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-retain-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = personal.toCompactString();

	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = true;
	EXPECT_THROW(LanModRecoveryJournal::persist(settings, personal.toCompactString()), fs::filesystem_error);
	{
		std::ifstream input(backup, std::ios::binary);
		EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), original);
	}
	ASSERT_TRUE(LanModRecoveryJournal::discard(settings));
	EXPECT_TRUE(LanModRecoveryJournal::persist(settings, personal.toCompactString()));
	ASSERT_TRUE(LanModRecoveryJournal::discard(settings));

#ifndef _WIN32
	fs::create_symlink("missing-target", backup);
	EXPECT_THROW(LanModRecoveryJournal::persist(settings, original), fs::filesystem_error);
	EXPECT_TRUE(fs::is_symlink(fs::symlink_status(backup)));
	EXPECT_FALSE(fs::exists(directory / "missing-target"));
#endif

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, UnrelatedPresetChangesCannotEraseLanRecoveryBackup)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-other-preset-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	personal["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = personal.toCompactString();
	ASSERT_TRUE(AtomicModSettings::replace(settings, original));
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));

	LanModSessionState::begin(personal);
	personal["presets"]["other"]["settings"]["hota"]["music"].Bool() = true;
	ASSERT_TRUE(LanModSessionState::restore(personal));
	ASSERT_TRUE(AtomicModSettings::replace(settings, personal.toCompactString()));
	EXPECT_NE(personal.toCompactString(), original);
	EXPECT_FALSE(LanModRecoveryJournal::discardIfMatches(settings, personal.toCompactString()));
	EXPECT_EQ(LanModRecoveryJournal::load(settings), original);
	EXPECT_TRUE(fs::exists(backup));

	ASSERT_TRUE(AtomicModSettings::replace(settings, original));
	EXPECT_TRUE(LanModRecoveryJournal::discardIfMatches(settings, original));
	EXPECT_FALSE(fs::exists(backup));
	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, CompleteLanRollbackRestoresUnrelatedPresetAndSubmodFlags)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-full-restore-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	personal["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["other"]["settings"]["hota"]["music"].Bool() = true;
	const std::string original = personal.toCompactString();
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));

	LanModSessionState::begin(personal);
	personal["presets"]["other"]["settings"]["hota"]["music"].Bool() = false;
	personal["presets"][LanModSessionState::temporaryPresetName()]["settings"]["hota"]["units"].Bool() = true;
	JsonNode restored = personal;
	ASSERT_TRUE(LanModSessionState::restore(restored));
	ASSERT_NE(restored.toCompactString(), original);
	ASSERT_TRUE(LanModSessionState::restoreCompleteBackupIfPresent(restored, personal, settings));
	EXPECT_EQ(restored.toCompactString(), original);
	ASSERT_TRUE(AtomicModSettings::replace(settings, restored.toCompactString()));
	EXPECT_TRUE(LanModRecoveryJournal::discardIfMatches(settings, restored.toCompactString()));
	EXPECT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(settings)));

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, ConflictingLanRecoveryBackupCannotReplaceOriginalSession)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-foreign-backup-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, personal.toCompactString()));

	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = true;
	LanModSessionState::begin(personal);
	JsonNode restored = personal;
	ASSERT_TRUE(LanModSessionState::restore(restored));
	const std::string embedded = restored.toCompactString();
	EXPECT_THROW(LanModSessionState::restoreCompleteBackupIfPresent(restored, personal, settings), std::runtime_error);
	EXPECT_EQ(restored.toCompactString(), embedded);
	EXPECT_TRUE(fs::exists(LanModRecoveryJournal::pathForSettings(settings)));

	ASSERT_TRUE(LanModRecoveryJournal::discard(settings));
	EXPECT_FALSE(LanModSessionState::restoreCompleteBackupIfPresent(restored, personal, settings));
	EXPECT_EQ(restored.toCompactString(), embedded);

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, StaleLanRecoveryBackupClearsOnlyAfterExactRestoration)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-stale-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	personal["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = personal.toCompactString();

	ASSERT_TRUE(AtomicModSettings::replace(settings, original));
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));

	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = true;
	ASSERT_TRUE(AtomicModSettings::replace(settings, personal.toCompactString()));
	EXPECT_FALSE(LanModRecoveryJournal::discardIfMatches(settings, personal.toCompactString()));
	EXPECT_EQ(LanModRecoveryJournal::load(settings), original);

	ASSERT_TRUE(AtomicModSettings::replace(settings, original));
	EXPECT_TRUE(LanModRecoveryJournal::discardIfMatches(settings, original));
	EXPECT_FALSE(fs::exists(backup));

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, RejectsUnreadableLanRecoveryBackupSizeBeforeWriting)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-size-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);
	const std::string oversized(static_cast<std::size_t>(LanModRecoveryJournal::maxBackupBytes) + 1, 'x');

	EXPECT_THROW(LanModRecoveryJournal::persist(settings, ""), std::runtime_error);
	EXPECT_THROW(LanModRecoveryJournal::persist(settings, oversized), std::runtime_error);
	EXPECT_FALSE(fs::exists(backup));

	const std::string original = R"({"activePreset":"personal","presets":{"personal":{"mods":["vcmi"]}}})";
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));
	EXPECT_EQ(LanModRecoveryJournal::load(settings), original);
	EXPECT_THROW(LanModRecoveryJournal::persist(settings, oversized), std::runtime_error);
	EXPECT_EQ(LanModRecoveryJournal::load(settings), original);

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, RecoveryBackupReaderRejectsNonRegularFilesAndOversize)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-read-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);
	const std::string original = R"({"activePreset":"personal","presets":{"personal":{"mods":["vcmi"]}}})";

	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));
	EXPECT_EQ(LanModRecoveryJournal::load(settings), original);
	ASSERT_TRUE(fs::remove(backup));
	{
		std::ofstream empty(backup, std::ios::binary);
		ASSERT_TRUE(empty.good());
	}
	EXPECT_THROW(LanModRecoveryJournal::load(settings), std::exception);
	ASSERT_TRUE(fs::remove(backup));
	{
		std::ofstream oversized(backup, std::ios::binary);
		ASSERT_TRUE(oversized.good());
		oversized.seekp(16 * 1024 * 1024);
		oversized.put('x');
		ASSERT_TRUE(oversized.good());
	}
	EXPECT_THROW(LanModRecoveryJournal::load(settings), std::exception);
	ASSERT_TRUE(fs::remove(backup));

#ifndef _WIN32
	fs::create_symlink("missing-target", backup);
	EXPECT_THROW(LanModRecoveryJournal::load(settings), std::exception);
	ASSERT_TRUE(fs::remove(backup));
	fs::create_directory(backup);
	EXPECT_THROW(LanModRecoveryJournal::load(settings), std::exception);
#endif
	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, DamagedMainSettingsRestoreFullIndependentPresetAndSubmods)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-recover-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);

	JsonNode personal;
	personal["activePreset"].String() = "personal";
	personal["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	personal["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	personal["presets"]["personal"]["settings"]["hota"]["music"].Bool() = true;
	personal["presets"]["another"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = personal.toCompactString();

	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, original));
	ASSERT_TRUE(AtomicModSettings::replace(settings, "{\"activePreset\":"));
	const JsonNode restored = LanModSessionState::restoreDamagedSettings(settings);
	EXPECT_EQ(restored.toCompactString(), original);
	std::ifstream input(settings, std::ios::binary);
	EXPECT_EQ(std::string((std::istreambuf_iterator<char>(input)), {}), original);
	EXPECT_FALSE(fs::exists(backup));

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, InvalidIndependentBackupCannotReplaceDamagedMainSettings)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-invalid-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);
	const std::string damaged = "{\"activePreset\":";
	ASSERT_TRUE(AtomicModSettings::replace(settings, damaged));
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, "{\"activePreset\":\"missing\",\"presets\":{}}"));

	EXPECT_THROW(LanModSessionState::restoreDamagedSettings(settings), std::exception);
	std::ifstream input(settings, std::ios::binary);
	EXPECT_EQ(std::string((std::istreambuf_iterator<char>(input)), {}), damaged);
	EXPECT_TRUE(fs::exists(backup));

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, ConcurrentIndependentLanBackupPublicationIsExclusive)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-backup-race-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path settings = directory / "modSettings.json";
	const fs::path backup = LanModRecoveryJournal::pathForSettings(settings);

	std::atomic<int> published{0};
	std::atomic<int> conflicts{0};
	std::atomic<int> unexpected{0};
	std::vector<std::string> snapshots;
	for(int i = 0; i < 12; ++i)
		snapshots.emplace_back(4096, static_cast<char>('A' + i));

	std::vector<std::thread> writers;
	for(int i = 0; i < 12; ++i)
	{
		writers.emplace_back([&, i]()
		{
			try
			{
				if(LanModRecoveryJournal::persist(settings, snapshots[i]))
					++published;
				else
					++unexpected;
			}
			catch(const fs::filesystem_error & error)
			{
				if(error.code() == std::make_error_code(std::errc::file_exists))
					++conflicts;
				else
					++unexpected;
			}
			catch(const std::exception &)
			{
				++unexpected;
			}
		});
	}
	for(auto & writer : writers)
		writer.join();

	EXPECT_EQ(published.load(), 1);
	EXPECT_EQ(conflicts.load(), 11);
	EXPECT_EQ(unexpected.load(), 0);
	std::ifstream input(backup, std::ios::binary);
	const std::string saved((std::istreambuf_iterator<char>(input)), {});
	EXPECT_TRUE(std::find(snapshots.begin(), snapshots.end(), saved) != snapshots.end());
	for(const auto & entry : fs::directory_iterator(directory))
		EXPECT_EQ(entry.path().filename().string().find(".pending."), std::string::npos);

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

#ifndef _WIN32
TEST(LanModSyncTest, ConcurrentAtomicWritesDoNotMixOrLeaveStagingFiles)
{
	const auto testDirectory = std::filesystem::temp_directory_path() /
		("vcmi-lan-parallel-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	std::filesystem::create_directory(testDirectory);
	const auto settings = testDirectory / "modSettings.json";

	std::atomic<int> failures{0};
	std::vector<std::thread> writers;
	for(int i = 0; i < 12; ++i)
	{
		writers.emplace_back([&, i]()
		{
			try
			{
				if(!AtomicModSettings::replace(settings, std::string(4096, static_cast<char>('A' + i))))
					++failures;
			}
			catch(const std::exception &)
			{
				++failures;
			}
		});
	}
	for(auto & writer : writers)
		writer.join();

	EXPECT_EQ(failures.load(), 0);
	std::ifstream file(settings, std::ios::binary);
	const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	EXPECT_EQ(content.size(), 4096);
	if(!content.empty())
		EXPECT_EQ(content, std::string(content.size(), content[0]));

	for(const auto & entry : std::filesystem::directory_iterator(testDirectory))
		EXPECT_FALSE(entry.path().filename().string().starts_with("modSettings.json.pending."))
			<< entry.path();

	std::filesystem::remove_all(testDirectory);
}
#endif

TEST(LanModSyncTest, ControlledRelaunchResumesOnlyOnce)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector().emplace_back("hota");
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, '1'));

	const std::string serialized = config.toCompactString();
	JsonNode nextProcess(serialized.data(), serialized.size(), "Controlled LAN relaunch test");

	EXPECT_EQ(LanModSessionState::recoverOnStartup(nextProcess, std::string(64, '1')), LanSessionStartupAction::RESUMED);
	EXPECT_EQ(nextProcess["activePreset"].String(), LanModSessionState::temporaryPresetName());
	EXPECT_TRUE(nextProcess["lanSession"]["relaunchToken"].isNull());
	EXPECT_FALSE(nextProcess["lanSession"]["originalPreset"].isNull());

	// If the resumed client crashes, the now-consumed token cannot bypass recovery again.
	EXPECT_EQ(LanModSessionState::recoverOnStartup(nextProcess, std::string(64, '1')), LanSessionStartupAction::RESTORED);
	EXPECT_EQ(nextProcess.toCompactString(), original);
}

TEST(LanModSyncTest, NormalDisconnectAfterControlledRelaunchRestoresExactPreset)
{
	JsonNode config;
	config["activePreset"].String() = "player";
	config["presets"]["player"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["player"]["mods"].Vector().emplace_back("maps");
	config["presets"]["player"]["settings"]["maps"]["large"].Bool() = true;
	config["presets"]["player"]["settings"]["maps"]["small"].Bool() = false;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	const std::string & temporary = LanModSessionState::temporaryPresetName();
	config["presets"][temporary]["mods"].Vector().emplace_back("hota");
	config["presets"][temporary]["settings"]["maps"]["large"].Bool() = false;
	config["presets"][temporary]["settings"]["maps"]["small"].Bool() = true;
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, '2'));

	const std::string onDisk = config.toCompactString();
	JsonNode restarted(onDisk.data(), onDisk.size(), "Restarted LAN preset test");
	EXPECT_EQ(LanModSessionState::recoverOnStartup(restarted, std::string(64, '2')), LanSessionStartupAction::RESUMED);
	EXPECT_EQ(restarted["activePreset"].String(), temporary);
	EXPECT_TRUE(restarted["presets"][temporary]["settings"]["maps"]["small"].Bool());

	// Leaving the multiplayer room restores personal and unrelated presets exactly.
	EXPECT_TRUE(LanModSessionState::restore(restarted));
	EXPECT_EQ(restarted.toCompactString(), original);
}

TEST(LanModSyncTest, CancellingLobbyJoinBeforeRelaunchRestoresOriginalSubmods)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["mods"].Vector().emplace_back("maps");
	config["presets"]["personal"]["settings"]["maps"]["large"].Bool() = true;
	config["presets"]["personal"]["settings"]["maps"]["small"].Bool() = false;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	const auto & temporary = LanModSessionState::temporaryPresetName();
	config["presets"][temporary]["mods"].Vector().emplace_back("host_mod");
	config["presets"][temporary]["settings"]["maps"]["large"].Bool() = false;
	config["presets"][temporary]["settings"]["maps"]["small"].Bool() = true;

	const std::string token(64, 'd');
	LanModSessionState::prepareControlledRelaunch(config, token);

	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, token), LanSessionStartupAction::NONE);
	EXPECT_FALSE(LanModSessionState::restore(config));
}

TEST(LanModSyncTest, RepeatedFailedLanJoinsRestoreOriginalPreset)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["mods"].Vector().emplace_back("hota");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	for(int attempt = 0; attempt < 2; ++attempt)
	{
		LanModSessionState::begin(config);
		const auto & temporary = LanModSessionState::temporaryPresetName();
		config["presets"][temporary]["mods"].Vector().emplace_back("host_mod");
		config["presets"][temporary]["settings"]["hota"]["units"].Bool() = true;

		EXPECT_TRUE(LanModSessionState::restore(config));
		EXPECT_EQ(config.toCompactString(), original);
	}
	EXPECT_FALSE(LanModSessionState::restore(config));
}

TEST(LanModSyncTest, WrongRelaunchTokenRestoresOriginalPreset)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = true;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, '3'));
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, std::string(64, '4')), LanSessionStartupAction::RESTORED);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, MissingRelaunchTokenRestoresInterruptedSession)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, '5'));
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, ""), LanSessionStartupAction::RESTORED);
	EXPECT_EQ(config.toCompactString(), original);
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, std::string(64, '5')), LanSessionStartupAction::NONE);
}

TEST(LanModSyncTest, RejectsInvalidOrDuplicateRelaunchMarker)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");

	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(64, '8')), std::runtime_error);
	LanModSessionState::begin(config);
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, ""), std::invalid_argument);
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(129, 'x')), std::invalid_argument);
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(63, 'a')), std::invalid_argument);
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(64, 'A')), std::invalid_argument);
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(63, 'a') + "\n"), std::invalid_argument);

	LanModSessionState::prepareControlledRelaunch(config, std::string(64, '6'));
	const std::string pending = config.toCompactString();
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(64, '7')), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), pending);
}

TEST(LanModSyncTest, CorruptedRelaunchSnapshotIsNotDiscarded)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, '8'));
	config["lanSession"]["originalPresetName"].String() = LanModSessionState::temporaryPresetName();
	const std::string corrupted = config.toCompactString();

	EXPECT_THROW(LanModSessionState::recoverOnStartup(config, std::string(64, '8')), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), corrupted);
	EXPECT_THROW(LanModSessionState::recoverOnStartup(config, std::string(64, '9')), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), corrupted);
}


TEST(LanModSyncTest, NumericRelaunchMarkerRestoresPresetWithoutCrashing)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["maps"]["small"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["maps"]["small"].Bool() = true;
	config["lanSession"]["relaunchToken"].Integer() = 42;

	const std::string persisted = config.toCompactString();
	JsonNode restarted(persisted.data(), persisted.size(), "Non-string LAN relaunch marker");
	EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(restarted));
	EXPECT_EQ(LanModSessionState::recoverOnStartup(restarted, std::string(64, 'a')),
		LanSessionStartupAction::RESTORED);
	EXPECT_EQ(restarted.toCompactString(), original);
}

TEST(LanModSyncTest, MalformedStoredSnapshotPreservesRecoveryData)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);

	config["lanSession"]["originalPresetName"].Integer() = 17;
	const std::string badName = config.toCompactString();
	EXPECT_THROW(LanModSessionState::restore(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), badName);

	config["lanSession"]["originalPresetName"].String() = "personal";
	config["lanSession"]["originalPreset"].String() = "not-a-preset";
	const std::string badPreset = config.toCompactString();
	EXPECT_THROW(LanModSessionState::recoverOnStartup(config, ""), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), badPreset);
}

TEST(LanModSyncTest, InvalidPersonalPresetCannotStartOrEraseRecoveryJournal)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Integer() = 1;
	const std::string invalidOriginal = config.toCompactString();

	EXPECT_THROW(LanModSessionState::begin(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), invalidOriginal);

	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	LanModSessionState::begin(config);
	config["lanSession"]["originalPreset"]["mods"].Vector().front().Integer() = 42;
	const std::string invalidSnapshot = config.toCompactString();

	EXPECT_THROW(LanModSessionState::restore(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), invalidSnapshot);
	EXPECT_THROW(LanModSessionState::recoverOnStartup(config, ""), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), invalidSnapshot);
}

TEST(LanModSyncTest, CorruptedTemporaryPresetCannotResumeControlledRelaunch)
{
	for(int damage = 0; damage < 2; ++damage)
	{
		JsonNode config;
		config["activePreset"].String() = "personal";
		config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
		config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
		const std::string original = config.toCompactString();

		LanModSessionState::begin(config);
		const std::string token(64, 'd');
		LanModSessionState::prepareControlledRelaunch(config, token);

		const auto & sessionName = LanModSessionState::temporaryPresetName();
		if(damage == 0)
			config["presets"][sessionName]["mods"].Vector().front().Integer() = 7;
		else
			config["presets"][sessionName]["settings"]["hota"]["units"].Integer() = 7;

		EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(config));
		EXPECT_EQ(LanModSessionState::recoverOnStartup(config, token), LanSessionStartupAction::RESTORED);
		EXPECT_EQ(config.toCompactString(), original);
	}
}

TEST(LanModSyncTest, MissingTemporaryPresetStillRestoresPersonalSubmods)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	const std::string token(64, 'e');
	LanModSessionState::prepareControlledRelaunch(config, token);
	config["presets"].Struct().erase(LanModSessionState::temporaryPresetName());

	EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(config));
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, token), LanSessionStartupAction::RESTORED);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, InvalidActivePresetTypeCannotStartLanSession)
{
	JsonNode config;
	config["activePreset"].Integer() = 1;
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	const std::string previous = config.toCompactString();
	EXPECT_THROW(LanModSessionState::begin(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), previous);
}

TEST(LanModSyncTest, InvalidPersistedRelaunchMarkerCannotBypassRecovery)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["hota"]["units"].Bool() = true;
	// An older or tampered journal must not keep the temporary preset active.
	config["lanSession"]["relaunchToken"].String() = "legacy-unusable-marker";

	EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(config));
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, "legacy-unusable-marker"), LanSessionStartupAction::RESTORED);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, NoSessionRecoveryIsReadOnly)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, std::string(64, 'a')), LanSessionStartupAction::NONE);
	EXPECT_FALSE(LanModSessionState::restore(config));
	EXPECT_THROW(LanModSessionState::prepareControlledRelaunch(config, std::string(64, 'a')), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, InvalidSessionStartIsReadOnly)
{
	JsonNode config;
	config["activePreset"].String() = "missing";
	const std::string original = config.toCompactString();

	EXPECT_THROW(LanModSessionState::begin(config), std::runtime_error);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, GeneratedRelaunchTokensAreUniqueAndCLICompatible)
{
	std::set<std::string> seen;

	for(int i = 0; i < 64; ++i)
	{
		const std::string token = LanRelaunchToken::generate();
		EXPECT_TRUE(LanRelaunchTokenFormat::isValid(token));
		EXPECT_TRUE(seen.insert(token).second);
	}

	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();
	LanModSessionState::begin(config);
	const std::string token = LanRelaunchToken::generate();
	LanModSessionState::prepareControlledRelaunch(config, token);

	const std::string onDisk = config.toCompactString();
	JsonNode relaunched(onDisk.data(), onDisk.size(), "Generated LAN token test");
	EXPECT_EQ(LanModSessionState::recoverOnStartup(relaunched, token), LanSessionStartupAction::RESUMED);
	EXPECT_TRUE(LanModSessionState::restore(relaunched));
	EXPECT_EQ(relaunched.toCompactString(), original);
}

TEST(LanModSyncTest, CleanShutdownRestoresExactPreset)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["mods"].Vector().emplace_back("maps");
	config["presets"]["personal"]["settings"]["maps"]["large"].Bool() = false;
	config["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
	const std::string original = config.toCompactString();

	EXPECT_FALSE(LanModSessionState::shouldRestoreOnShutdown(config));
	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector().emplace_back("hota");
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["maps"]["large"].Bool() = true;

	EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(config));
	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
	EXPECT_FALSE(LanModSessionState::shouldRestoreOnShutdown(config));
}

TEST(LanModSyncTest, PendingRelaunchSkipsShutdownRollbackButConsumedMarkerAllowsIt)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["hota"]["units"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["hota"]["units"].Bool() = true;
	LanModSessionState::prepareControlledRelaunch(config, std::string(64, 'b'));
	const std::string persisted = config.toCompactString();

	EXPECT_FALSE(LanModSessionState::shouldRestoreOnShutdown(config));
	EXPECT_EQ(config.toCompactString(), persisted);
	EXPECT_EQ(LanModSessionState::recoverOnStartup(config, std::string(64, 'b')), LanSessionStartupAction::RESUMED);
	EXPECT_TRUE(LanModSessionState::shouldRestoreOnShutdown(config));
	EXPECT_TRUE(LanModSessionState::restore(config));
	EXPECT_EQ(config.toCompactString(), original);
}

#if defined(__linux__) && !defined(VCMI_MOBILE)
TEST(LanModSyncTest, DesktopRelaunchUsesOriginalAppImageInsteadOfTemporaryMount)
{
	const std::filesystem::path mountedClient("/tmp/.mount_vcmi/usr/bin/vcmiclient");
	const std::filesystem::path originalImage("/home/player/VCMI.AppImage");
	const char * imagePath = "/home/player/VCMI.AppImage";
	const char * mountPath = "/tmp/.mount_vcmi";

	EXPECT_EQ(LanRelaunchProcess::executableForRelaunch(mountedClient, imagePath, mountPath), originalImage);
	// Do not restart an unrelated AppImage for normal installations or for
	// other mounted archives that happen to share the same path prefix.
	EXPECT_EQ(LanRelaunchProcess::executableForRelaunch("/usr/bin/vcmiclient", imagePath, mountPath),
		std::filesystem::path("/usr/bin/vcmiclient"));
	EXPECT_EQ(LanRelaunchProcess::executableForRelaunch("/tmp/.mount_vcmi-other/usr/bin/vcmiclient", imagePath, mountPath),
		std::filesystem::path("/tmp/.mount_vcmi-other/usr/bin/vcmiclient"));
	EXPECT_EQ(LanRelaunchProcess::executableForRelaunch(mountedClient, nullptr, mountPath), mountedClient);
	EXPECT_EQ(LanRelaunchProcess::executableForRelaunch(mountedClient, imagePath, nullptr), mountedClient);
	EXPECT_EQ(LanRelaunchProcess::executableForRelaunch(mountedClient, "VCMI.AppImage", mountPath), mountedClient);
}
#endif

#if !defined(VCMI_MOBILE) && !defined(_WIN32)
TEST(LanModSyncTest, RestoredPersonalPresetRestartDoesNotPassLanRejoinToken)
{
	namespace fs = std::filesystem;
	const auto directory = fs::temp_directory_path() / ("vcmi-lan-personal-restart-" + LanRelaunchToken::generate());
	fs::create_directories(directory);
	const auto cleanup = vstd::makeScopeGuard([&]()
	{
		std::error_code ignored;
		fs::remove_all(directory, ignored);
	});

	const auto executable = directory / "check-no-lan-token.sh";
	{
		std::ofstream script(executable);
		ASSERT_TRUE(script.good());
		script << "#!/bin/sh\n[ \"$#\" -eq 0 ]\n";
	}
	fs::permissions(executable, fs::perms::owner_exec, fs::perm_options::add);
	const auto pid = LanRelaunchProcess::spawnRestoredPreset(executable);
	int status = 0;
	ASSERT_EQ(::waitpid(static_cast<pid_t>(pid), &status, 0), static_cast<pid_t>(pid));
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);
}
#endif

#if !defined(VCMI_MOBILE) && !defined(_WIN32)
TEST(LanModSyncTest, ControlledDesktopRelaunchKeepsExplicitAutoSkip)
{
	namespace fs = std::filesystem;
	const auto directory = fs::temp_directory_path() / ("vcmi-lan-autoskip-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const auto cleanup = vstd::makeScopeGuard([&]()
	{
		std::error_code ignored;
		fs::remove_all(directory, ignored);
	});
	const auto executable = directory / "check-arguments.sh";
	{
		std::ofstream script(executable);
		ASSERT_TRUE(script.good());
		script << "#!/bin/sh\n[ \"$#\" -eq 3 ] && [ \"$1\" = --lan-relaunch-token ] "
			"&& [ \"$2\" = " << std::string(64, 'a') << " ] && [ \"$3\" = --autoSkip ]\n";
	}
	fs::permissions(executable, fs::perms::owner_exec, fs::perm_options::add);
	const auto pid = LanRelaunchProcess::spawnWithRollback(executable,
		[](){ return std::string(64, 'a'); }, [](){}, true);
	int status = 0;
	ASSERT_EQ(::waitpid(static_cast<pid_t>(pid), &status, 0), static_cast<pid_t>(pid));
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);
}
#endif

#ifndef VCMI_MOBILE
TEST(LanModSyncTest, DesktopRelaunchResolvesActualExecutablePath)
{
	const std::filesystem::path executable(boost::dll::program_location().native());
	ASSERT_TRUE(executable.is_absolute());
	ASSERT_TRUE(std::filesystem::is_regular_file(executable));
#ifdef __linux__
	EXPECT_TRUE(std::filesystem::equivalent(executable, std::filesystem::path("/proc/self/exe")));
#endif
}
#endif

TEST(LanModSyncTest, DesktopRelaunchRejectsInvalidTokensBeforeCreatingProcesses)
{
	const std::string validToken(64, 'a');
	EXPECT_TRUE(LanRelaunchProcess::isValidToken(validToken));
	EXPECT_TRUE(LanRelaunchProcess::isValidToken(std::string(64, '0')));
	EXPECT_FALSE(LanRelaunchProcess::isValidToken(std::string(63, 'a')));
	EXPECT_FALSE(LanRelaunchProcess::isValidToken(std::string(65, 'a')));
	EXPECT_FALSE(LanRelaunchProcess::isValidToken(std::string(64, 'A')));
	EXPECT_FALSE(LanRelaunchProcess::isValidToken(std::string(63, 'a') + "z"));
	EXPECT_FALSE(LanRelaunchProcess::isValidToken(std::string(63, 'a') + "\n"));
	EXPECT_FALSE(LanRelaunchProcess::isValidToken(std::string(63, 'a') + std::string(1, '\0')));

#if !defined(VCMI_MOBILE)
	EXPECT_THROW(LanRelaunchProcess::spawn({}, validToken), std::invalid_argument);
	EXPECT_THROW(LanRelaunchProcess::spawn("vcmi-client", std::string(64, 'g')), std::invalid_argument);
#ifndef _WIN32
	EXPECT_THROW(LanRelaunchProcess::spawn("/__vcmi_lan_relaunch_missing__", validToken), std::system_error);
#endif
#endif
}

#ifndef VCMI_MOBILE
TEST(LanModSyncTest, FailedDesktopRelaunchRestoresSavedPersonalPreset)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["maps"]["large"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["maps"]["large"].Bool() = true;

	int prepared = 0;
	int restored = 0;
	EXPECT_THROW(LanRelaunchProcess::spawnWithRollback("/__vcmi_lan_relaunch_missing__",
		[&]()
		{
			++prepared;
			const std::string token(64, 'a');
			LanModSessionState::prepareControlledRelaunch(config, token);
			return token;
		},
		[&]()
		{
			++restored;
			EXPECT_TRUE(LanModSessionState::restore(config));
		}), std::system_error);

	EXPECT_EQ(prepared, 1);
	EXPECT_EQ(restored, 1);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, FailedMarkerPersistenceRestoresPersonalPreset)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	config["presets"]["personal"]["settings"]["maps"]["large"].Bool() = false;
	const std::string original = config.toCompactString();

	LanModSessionState::begin(config);
	config["presets"][LanModSessionState::temporaryPresetName()]["settings"]["maps"]["large"].Bool() = true;
	int restored = 0;

	// A failed persistence acknowledgement can occur after the marker has been written.
	EXPECT_THROW(LanRelaunchProcess::spawnWithRollback("/__vcmi_lan_relaunch_missing__",
		[&]() -> std::string
		{
			LanModSessionState::prepareControlledRelaunch(config, std::string(64, 'c'));
			throw std::runtime_error("marker persistence failed");
		},
		[&]()
		{
			++restored;
			EXPECT_TRUE(LanModSessionState::restore(config));
		}), std::runtime_error);

	EXPECT_EQ(restored, 1);
	EXPECT_EQ(config.toCompactString(), original);
}

TEST(LanModSyncTest, FailedRelaunchReportsPresetRestoreFailureWithoutDiscardingJournal)
{
	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);
	const std::string token(64, 'b');

	std::string error;
	try
	{
		LanRelaunchProcess::spawnWithRollback("/__vcmi_lan_relaunch_missing__",
			[&]()
			{
				LanModSessionState::prepareControlledRelaunch(config, token);
				return token;
			},
			[]()
			{
				throw std::runtime_error("recovery storage unavailable");
			});
		FAIL() << "Missing executable must cause a relaunch error";
	}
	catch(const std::runtime_error & e)
	{
		error = e.what();
	}

	EXPECT_NE(error.find("LAN client relaunch failed"), std::string::npos);
	EXPECT_NE(error.find("recovery storage unavailable"), std::string::npos);
	EXPECT_EQ(config["lanSession"]["relaunchToken"].String(), token);
	EXPECT_FALSE(config["lanSession"]["originalPreset"].isNull());
}
#endif

#if !defined(VCMI_MOBILE) && !defined(_WIN32)
TEST(LanModSyncTest, SuccessfulDesktopRelaunchPreservesMarkerForReplacement)
{
	const std::filesystem::path executable("/bin/true");
	if(!std::filesystem::exists(executable))
		GTEST_SKIP() << "The POSIX smoke-test executable is not installed";

	JsonNode config;
	config["activePreset"].String() = "personal";
	config["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	LanModSessionState::begin(config);

	int prepared = 0;
	int restored = 0;
	const std::string token(64, 'a');
	const auto pid = LanRelaunchProcess::spawnWithRollback(executable,
		[&]()
		{
			++prepared;
			LanModSessionState::prepareControlledRelaunch(config, token);
			return token;
		},
		[&]()
		{
			++restored;
			LanModSessionState::restore(config);
		});

	int status = 0;
	ASSERT_EQ(::waitpid(static_cast<pid_t>(pid), &status, 0), static_cast<pid_t>(pid));
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);
	EXPECT_EQ(prepared, 1);
	EXPECT_EQ(restored, 0);
	EXPECT_EQ(config["lanSession"]["relaunchToken"].String(), token);
	EXPECT_EQ(config["activePreset"].String(), LanModSessionState::temporaryPresetName());
}
#endif



#if !defined(VCMI_MOBILE)
static void verifyDesktopClientRecoveryAfterCrash(bool staged, const std::string & downloadedDigest = {}, bool repeat = false,
	const LanRejoinTarget * liveTarget = nullptr,
	const std::function<void(const LanRejoinTarget &)> & verifyStagedJoin = {},
	const ModArchiveManifest & hostArchives = {})
{
	ASSERT_EQ(liveTarget != nullptr, static_cast<bool>(verifyStagedJoin));
	// Exercise the linked desktop executable, not a simulated ModManager.
	// Use only the tiny redistributable test mod created by the CI workflow.
	const char * requiredMod = std::getenv("VCMI_LAN_TEST_REQUIRED_MOD");
	if(!requiredMod || std::string(requiredMod) != "lan-ci-fixture")
		GTEST_SKIP() << "Requires the public installed-only LAN CI fixture";

	namespace fs = std::filesystem;
#ifdef _WIN32
	const char * recoveryBin = std::getenv(staged ? "VCMI_LAN_TEST_WINDOWS_STAGED_BIN" : "VCMI_LAN_TEST_WINDOWS_RECOVERY_BIN");
	const char * recoveryConfig = std::getenv(staged ? "VCMI_LAN_TEST_WINDOWS_STAGED_CONFIG" : "VCMI_LAN_TEST_WINDOWS_RECOVERY_CONFIG");
	if(!recoveryBin || !recoveryConfig)
		GTEST_SKIP() << "Requires the isolated Windows recovery profile";
	const fs::path executable = fs::path(recoveryBin) / "VCMI_client.exe";
	const fs::path modSettings = fs::path(recoveryConfig) / "modSettings.json";
	ASSERT_TRUE(fs::is_regular_file(executable));
	ASSERT_TRUE(fs::is_directory(modSettings.parent_path()));
	ASSERT_EQ(fs::is_regular_file(modSettings), repeat);
	ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(modSettings)));
	const fs::path userData = modSettings.parent_path().parent_path();
	const fs::path processLog = userData / "logs" / "VCMI_Client_log.txt";
	const fs::path controlledLog = processLog.parent_path()
		/ (repeat ? "repeat-controlled-client.log" : "controlled-client.log");
	if(repeat)
	{
		ASSERT_TRUE(staged);
		ASSERT_TRUE(fs::is_regular_file(processLog));
		fs::rename(processLog, processLog.parent_path() / "first-recovered-client.log");
	}
	const auto logContains = [](const fs::path & path, const std::string & needle)
	{
		std::ifstream file(path, std::ios::binary);
		const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		return content.find(needle) != std::string::npos;
	};
	std::optional<std::string> stagedDigest;
	std::optional<LanModPackageStage::CachedHostPreparation> mixedPlan;
	std::map<fs::path, std::string> installedDigests;
	std::optional<fs::path> secondCachedArchive;
	if(staged)
	{
		ASSERT_FALSE(downloadedDigest.empty());
		ASSERT_FALSE(fs::exists(userData / "Mods" / requiredMod));
		stagedDigest = downloadedDigest;
		ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(userData, requiredMod, *stagedDigest));
		ASSERT_TRUE(hostArchives.contains(requiredMod));
		ASSERT_EQ(hostArchives.at(requiredMod).sha256, *stagedDigest);
		ASSERT_TRUE(hostArchives.contains("lan-ci-extra"));
		secondCachedArchive = LanModArchiveCache::findVerifiedArchive(userData, "lan-ci-extra", hostArchives.at("lan-ci-extra").sha256);
		const auto installedRoot = userData / "Mods" / "lan-ci-extra";
		for(const auto & file : {installedRoot / "mod.json", installedRoot / "Mods" / "units" / "mod.json",
			installedRoot / "assets" / "payload.bin"})
		{
			const auto digest = ModArchiveDigest::sha256File(file);
			ASSERT_TRUE(digest) << file;
			installedDigests.emplace(file, *digest);
		}
		const ModListVerificationStatus statuses = {{requiredMod, ModVerificationStatus::NOT_INSTALLED},
			{"lan-ci-extra", ModVerificationStatus::DISABLED}, {"lan-ci-extra.units", ModVerificationStatus::DISABLED}};
		mixedPlan = LanModPackageStage::prepareCachedHostPlan(statuses, hostArchives,
			{"lan-ci-extra", "lan-ci-extra.units"}, userData);
		ASSERT_TRUE(mixedPlan);
		const ModArchiveHashes expectedStaged = {{requiredMod, *stagedDigest}};
		ASSERT_EQ(mixedPlan->staged, expectedStaged);
		ASSERT_TRUE(mixedPlan->plan.activate.contains("lan-ci-extra"));
		ASSERT_TRUE(mixedPlan->plan.activate.contains("lan-ci-extra.units"));
	}
#else
	ASSERT_FALSE(staged);
	ASSERT_FALSE(repeat);
	ASSERT_TRUE(downloadedDigest.empty());
	const fs::path executable = fs::current_path() / "vcmiclient";
	if(!fs::is_regular_file(executable))
		GTEST_SKIP() << "Requires a linked vcmiclient executable";

	const fs::path sandbox = fs::temp_directory_path() / ("vcmi-lan-process-" + LanRelaunchToken::generate());
	const fs::path configRoot = sandbox / "config";
	const fs::path modSettings = configRoot / "vcmi" / "modSettings.json";
	ASSERT_TRUE(fs::create_directories(modSettings.parent_path()));
	const auto cleanup = vstd::makeScopeGuard([&]()
	{
		std::error_code error;
		fs::remove_all(sandbox, error);
	});
#endif

	JsonNode original;
	original["activePreset"].String() = "personal";
	original["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
	// The real client persists the built-in core mod in every normalized preset.
	original["presets"]["personal"]["mods"].Vector().emplace_back("core");
	original["presets"]["personal"]["settings"].Struct();
	// Normal VCMI startup records the installed nested mod as disabled.
	original["presets"]["personal"]["settings"]["lan-ci-extra"]["units"].Bool() = false;
#ifdef _WIN32
	original["presets"]["alternate"] = original["presets"]["personal"];
	original["presets"]["alternate"]["settings"]["lan-ci-extra"]["units"].Bool() = true;
#endif
	std::string originalBytes = original.toCompactString();
#ifdef _WIN32
	if(repeat)
	{
		// Start the second session from the settings actually restored by the first client.
		std::ifstream input(modSettings, std::ios::binary);
		ASSERT_TRUE(input.good());
		originalBytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
		const JsonNode recovered(originalBytes.data(), originalBytes.size(), "Recovered Windows LAN settings");
		ASSERT_TRUE(recovered["lanSession"].isNull());
		ASSERT_EQ(recovered["activePreset"].String(), "personal");
		ASSERT_EQ(recovered["presets"].toCompactString(), original["presets"].toCompactString());
		original = recovered;
	}
#endif
	JsonNode session = original;
	LanModSessionState::begin(session);
	ModSyncPlan installedOnly;
	installedOnly.activate.insert(requiredMod);
	#ifdef _WIN32
	if(staged)
		LanModSessionState::applyStagedPlan(session, mixedPlan->plan, mixedPlan->staged);
	else
#endif
		LanModSessionState::applyInstalledOnlyPlan(session, installedOnly);
#ifdef _WIN32
	// Headless startup mounts the archive; the optional live fixture then
	// registers a peer using the target persisted by that startup.
	if(liveTarget)
		LanModSessionState::setRejoinTarget(session, *liveTarget);
	else
		LanModSessionState::setRejoinTarget(session, {"127.0.0.1", 1, true, {"Guest"}, false});
#else
	LanModSessionState::setRejoinTarget(session, {"127.0.0.1", 3030, true, {"Guest"}, false});
#endif
	const std::string token = LanRelaunchToken::generate();
	LanModSessionState::prepareControlledRelaunch(session, token);
	// Match the production sequence: original settings, durable recovery backup,
	// then the temporary LAN preset. A crash must recover the original bytes.
	if(!repeat)
		ASSERT_TRUE(AtomicModSettings::replace(modSettings, originalBytes));
	ASSERT_TRUE(LanModRecoveryJournal::persist(modSettings, originalBytes));
	ASSERT_TRUE(AtomicModSettings::replace(modSettings, session.toCompactString()));

#ifdef _WIN32
	using Child = HANDLE;
	const auto launch = [&](bool controlled) -> Child
	{
		std::wstring command = L"\"" + executable.native() + L"\" --headless --nointro";
		if(controlled)
		{
			command += L" --lan-relaunch-token ";
			command.append(token.begin(), token.end());
		}
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION process{};
		if(!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
			CREATE_NO_WINDOW, nullptr, executable.parent_path().c_str(), &startup, &process))
		{
			ADD_FAILURE() << "CreateProcessW failed: " << GetLastError();
			return nullptr;
		}
		CloseHandle(process.hThread);
		return process.hProcess;
	};
	const auto stop = [](Child & child)
	{
		if(!child)
			return false;
		const bool killed = WaitForSingleObject(child, 0) == WAIT_TIMEOUT
			&& TerminateProcess(child, 1) != 0;
		const DWORD result = WaitForSingleObject(child, 30000);
		CloseHandle(child);
		child = nullptr;
		EXPECT_EQ(result, WAIT_OBJECT_0);
		return killed && result == WAIT_OBJECT_0;
	};
#else
	using Child = pid_t;
	const auto launch = [&](bool controlled) -> Child
	{
		const pid_t child = ::fork();
		if(child == 0)
		{
			if(::setenv("XDG_CONFIG_HOME", configRoot.c_str(), 1) != 0)
				::_exit(126);
			::setenv("SDL_VIDEODRIVER", "dummy", 1);
			::setenv("SDL_AUDIODRIVER", "dummy", 1);
			if(controlled)
				::execl(executable.c_str(), executable.c_str(), "--headless", "--nointro",
					"--lan-relaunch-token", token.c_str(), static_cast<char *>(nullptr));
			else
				::execl(executable.c_str(), executable.c_str(), "--headless", "--nointro",
					static_cast<char *>(nullptr));
			::_exit(127);
		}
		return child;
	};

	const auto stop = [](pid_t & pid)
	{
		if(pid <= 0)
			return;
		::kill(pid, SIGKILL); // Intentionally simulate a crashed client.
		int status = 0;
		while(::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
		pid = -1;
	};
#endif

	const auto observe = [&](Child & pid, bool resumed)
	{
#ifdef _WIN32
		for(int attempt = 0; attempt < 1200; ++attempt)
#else
		for(int attempt = 0; attempt < 120; ++attempt)
#endif
		{
			try
			{
				std::ifstream input(modSettings, std::ios::binary);
				if(input)
				{
					const std::string bytes((std::istreambuf_iterator<char>(input)),
						std::istreambuf_iterator<char>());
					JsonNode state(bytes.data(), bytes.size(), "Real VCMI LAN process settings");
					const JsonNode & current = state;
					if(resumed)
					{
						const JsonNode & temporary = current["presets"][LanModSessionState::temporaryPresetName()]["mods"];
						if(current["activePreset"].isString()
							&& current["activePreset"].String() == LanModSessionState::temporaryPresetName()
							&& current["lanSession"]["relaunchToken"].isNull()
							&& temporary.isVector()
							&& std::find(temporary.Vector().begin(), temporary.Vector().end(),
								JsonNode(requiredMod)) != temporary.Vector().end()
#ifdef _WIN32
							&& fs::is_regular_file(LanModRecoveryJournal::pathForSettings(modSettings))
							&& (!staged || (logContains(processLog, std::string("Mounted verified LAN host mod: ") + requiredMod)
								&& logContains(processLog, "Mod filesystems:")
								&& !logContains(processLog, "Mounted verified LAN host mod: lan-ci-extra")
								&& std::find(temporary.Vector().begin(), temporary.Vector().end(), JsonNode("lan-ci-extra")) != temporary.Vector().end()
								&& current["presets"][LanModSessionState::temporaryPresetName()]["settings"]["lan-ci-extra"]["units"].Bool()
								&& current["presets"]["alternate"].toCompactString() == original["presets"]["alternate"].toCompactString()))
#endif
							)
							return true;
					}
					else if(current["lanSession"].isNull()
						&& current["activePreset"].isString()
						&& current["activePreset"].String() == "personal"
						&& current["presets"]["personal"].toCompactString()
							== original["presets"]["personal"].toCompactString()
						&& !fs::exists(LanModRecoveryJournal::pathForSettings(modSettings))
#ifdef _WIN32
						&& current["presets"].toCompactString() == original["presets"].toCompactString()
						&& (!staged || logContains(processLog, "Mod filesystems:"))
#endif
						)
						return true;
				}
			}
			catch(const std::exception &)
			{
				// The other process might be atomically replacing this file.
			}
#ifdef _WIN32
			if(WaitForSingleObject(pid, 0) != WAIT_TIMEOUT)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
#else
			int status = 0;
			if(::waitpid(pid, &status, WNOHANG) == pid)
			{
				pid = -1;
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
#endif
		}
		return false;
	};

	Child first = launch(true);
	const auto cleanupFirst = vstd::makeScopeGuard([&]() { stop(first); });
#ifdef _WIN32
	ASSERT_NE(first, nullptr);
#else
	ASSERT_GT(first, 0);
#endif
	const bool resumed = observe(first, true);
#ifdef _WIN32
	ASSERT_TRUE(stop(first)) << "Controlled Windows client must be forcibly terminated, not exit normally";
#else
	stop(first);
#endif
	ASSERT_TRUE(resumed) << "vcmiclient failed to consume the one-shot token and activate the host mod";
#ifdef _WIN32
	if(staged)
	{
		ASSERT_TRUE(fs::is_regular_file(processLog));
		fs::rename(processLog, controlledLog);
	}
#endif

	if(liveTarget)
	{
		std::ifstream input(modSettings, std::ios::binary);
		ASSERT_TRUE(input.good());
		const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		const JsonNode persisted(bytes.data(), bytes.size(), "Controlled desktop LAN settings");
		const auto target = LanModSessionState::getRejoinTarget(persisted);
		ASSERT_TRUE(target.has_value());
		ASSERT_EQ(target->hostname, liveTarget->hostname);
		ASSERT_EQ(target->port, liveTarget->port);
		ASSERT_EQ(target->previewCapability, liveTarget->previewCapability);
		ASSERT_EQ(target->playerNames, liveTarget->playerNames);
		ASSERT_EQ(target->loadGame, liveTarget->loadGame);
		ASSERT_EQ(target->approvedHostModsSha256, liveTarget->approvedHostModsSha256);
		ASSERT_NO_FATAL_FAILURE(verifyStagedJoin(*target));
	}

	// A fresh client without a one-shot token must recover the exact personal
	// preset after the first client is forcibly terminated.
	Child second = launch(false);
	const auto cleanupSecond = vstd::makeScopeGuard([&]() { stop(second); });
#ifdef _WIN32
	ASSERT_NE(second, nullptr);
#else
	ASSERT_GT(second, 0);
#endif
	const bool recovered = observe(second, false);
	stop(second);
	if(!recovered)
	{
		std::ifstream finalFile(modSettings, std::ios::binary);
		const std::string finalBytes((std::istreambuf_iterator<char>(finalFile)),
			std::istreambuf_iterator<char>());
		ADD_FAILURE() << "vcmiclient failed to restore the personal preset after a crash. "
			<< "Final mod settings: " << finalBytes;
	}
#ifdef _WIN32
	if(staged)
	{
		EXPECT_FALSE(logContains(processLog, std::string("Mounted verified LAN host mod: ") + requiredMod));
		EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(userData, requiredMod, *stagedDigest));
		EXPECT_FALSE(fs::exists(userData / "Mods" / requiredMod));
		EXPECT_EQ(LanModArchiveCache::findVerifiedArchive(userData, "lan-ci-extra", hostArchives.at("lan-ci-extra").sha256), secondCachedArchive);
		for(const auto & [file, digest] : installedDigests)
			EXPECT_EQ(ModArchiveDigest::sha256File(file), std::optional<std::string>(digest)) << file;
	}
#endif
}

TEST(LanModSyncTest, RealDesktopClientProcessesResumeInstalledModThenRecoverAfterCrash)
{
	ASSERT_NO_FATAL_FAILURE(verifyDesktopClientRecoveryAfterCrash(false));
}

#endif

#if !defined(VCMI_MOBILE) && !defined(_WIN32)
static void verifyDesktopClientMountAndRecovery(const std::string & rootId,
	const std::filesystem::path & downloadedUserData = {}, const std::string & expectedDigest = {},
	const std::function<void(const LanRejoinTarget &)> & verifyStagedJoin = {}, const ModArchiveHashes & additionalRoots = {},
	const LanRejoinTarget & selectedHost = {"127.0.0.1", 3030, true, {"Guest"}, false, {}},
	std::function<void()> * deferredRecovery = nullptr, std::filesystem::path * profileConfigHome = nullptr)
{
	// The public fixture verifies the real mount before gameplay loading.
	// Full game data also permits checking mod parsing.
	namespace fs = std::filesystem;
	const fs::path executable = fs::current_path() / "vcmiclient";
	ASSERT_TRUE(fs::is_regular_file(executable));
	const bool fullGameData = std::getenv("VCMI_LAN_TEST_COMPLETE_H3_DATA") != nullptr;

	// For match fixtures, the outer isolated profile owns the deferred recovery files.
	ASSERT_TRUE(!deferredRecovery || !downloadedUserData.empty());
	ASSERT_TRUE(!profileConfigHome || deferredRecovery);
	const bool reuseProfile = profileConfigHome && !profileConfigHome->empty();
	const fs::path sandbox = reuseProfile ? profileConfigHome->parent_path()
		: (deferredRecovery ? downloadedUserData.parent_path() : fs::temp_directory_path())
			/ ("vcmi-lan-staged-process-" + LanRelaunchToken::generate());
	const fs::path dataHome = downloadedUserData.empty() ? sandbox / "data" : downloadedUserData.parent_path();
	const fs::path userData = dataHome / "vcmi";
	const fs::path configHome = sandbox / "config";
	const fs::path modSettings = configHome / "vcmi" / "modSettings.json";
	if(downloadedUserData.empty())
		ASSERT_TRUE(fs::create_directories(userData));
	else
	{
		ASSERT_EQ(userData, downloadedUserData);
		ASSERT_TRUE(fs::is_directory(userData));
		ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(userData, rootId, expectedDigest));
	}
	if(reuseProfile)
	{
		ASSERT_EQ(*profileConfigHome, configHome);
		ASSERT_TRUE(fs::is_regular_file(modSettings));
		ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(modSettings)));
	}
	else
	{
		ASSERT_TRUE(fs::create_directories(modSettings.parent_path()));
		if(profileConfigHome)
			*profileConfigHome = configHome;
	}
	pid_t first = -1;
	const auto stop = [](pid_t & pid)
	{
		if(pid <= 0)
			return;
		::kill(pid, SIGKILL);
		int status = 0;
		while(::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
		pid = -1;
	};
	const auto cleanup = vstd::makeScopeGuard([&]()
	{
		stop(first);
		if(!deferredRecovery)
		{
			std::error_code error;
			fs::remove_all(sandbox, error);
		}
	});

	// Keep original game resources available without exposing an installed copy
	// of the transferred mod to the guest's resource discovery.
	const std::string privateRoot = rootId == "lan-ci-extra" || !additionalRoots.empty() ? "lan-ci-private" : "lan-ci-extra";
	if(!reuseProfile)
	{
		const fs::path installedData(VCMIDirs::get().userDataPath().native());
		for(const char * folder : {"Data", "Maps", "Mp3"})
		{
			if(fs::is_directory(installedData / folder))
				fs::create_directory_symlink(fs::absolute(installedData / folder), userData / folder);
		}
		ASSERT_TRUE(fs::create_directories(userData / "Mods"));
		for(const auto & entry : fs::directory_iterator(installedData / "Mods"))
		{
			if(entry.is_directory() && entry.path().filename() != rootId
				&& !additionalRoots.contains(entry.path().filename().string()))
				fs::create_directory_symlink(fs::absolute(entry.path()), userData / "Mods" / entry.path().filename());
		}
		if(privateRoot != "lan-ci-extra")
			fs::copy(installedData / "Mods" / "lan-ci-extra", userData / "Mods" / privateRoot, fs::copy_options::recursive);
	}
	const std::string privateSubmod = privateRoot + ".units";
	ASSERT_FALSE(fs::exists(userData / "Mods" / rootId));
	ASSERT_TRUE(fs::is_regular_file(userData / "Mods" / privateRoot / "mod.json"));
	ASSERT_TRUE(fs::is_regular_file(userData / "Mods" / privateRoot / "Mods" / "units" / "mod.json"));

	std::optional<std::string> digest;
	if(downloadedUserData.empty())
	{
		const fs::path archive = sandbox / "host.zip";
		zipFile writer = zipOpen(archive.string().c_str(), APPEND_STATUS_CREATE);
		ASSERT_NE(writer, nullptr);
		const std::string definition = R"({"name":"LAN staged startup test","author":"VCMI test","version":"1.0","modType":"Mechanics","settings":{}})";
		for(const std::string & entryName : {rootId + "/mod.json", rootId + "/Mods/wanted/mod.json", rootId + "/Mods/unwanted/mod.json"})
		{
			ASSERT_EQ(zipOpenNewFileInZip(writer, entryName.c_str(), nullptr,
				nullptr, 0, nullptr, 0, nullptr, Z_DEFLATED, Z_DEFAULT_COMPRESSION), ZIP_OK);
			ASSERT_EQ(zipWriteInFileInZip(writer, definition.data(), static_cast<unsigned int>(definition.size())), ZIP_OK);
			ASSERT_EQ(zipCloseFileInZip(writer), ZIP_OK);
		}
		ASSERT_EQ(zipClose(writer, nullptr), ZIP_OK);
		digest = ModArchiveDigest::sha256File(archive, LanModArchiveCache::maxArchiveBytes);
		ASSERT_TRUE(digest);
		ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(userData, rootId, *digest, archive));
	}
	else
		digest = expectedDigest;
	ModArchiveHashes staged = additionalRoots;
	staged.emplace(rootId, *digest);
	ModArchiveManifest hostArchives;
	ModListVerificationStatus hostStatuses;
	for(const auto & [id, sha] : staged)
	{
		ASSERT_FALSE(fs::exists(userData / "Mods" / id));
		const auto cached = LanModArchiveCache::findVerifiedArchive(userData, id, sha);
		ASSERT_TRUE(cached);
		hostArchives.emplace(id, ModArchiveManifestEntry{sha, static_cast<std::int64_t>(fs::file_size(*cached))});
		hostStatuses.emplace(id, ModVerificationStatus::NOT_INSTALLED);
	}
	if(staged.contains("lan-ci-extra"))
		hostStatuses.emplace("lan-ci-extra.units", ModVerificationStatus::NOT_INSTALLED);
	if(downloadedUserData.empty())
		hostStatuses.emplace(rootId + ".wanted", ModVerificationStatus::NOT_INSTALLED);
	hostStatuses.emplace(privateRoot, ModVerificationStatus::EXCESSIVE);
	hostStatuses.emplace(privateSubmod, ModVerificationStatus::EXCESSIVE);
	std::vector<TModID> installedMods{privateRoot, privateSubmod};
	// Keep the fixture locally installed but disabled unless it is a staged root.
	const std::string localRoot = staged.contains("lan-ci-fixture") ? "" : "lan-ci-fixture";
	if(!localRoot.empty())
	{
		ASSERT_TRUE(fs::is_regular_file(userData / "Mods" / localRoot / "mod.json"));
		installedMods.push_back(localRoot);
		hostStatuses.emplace(localRoot, ModVerificationStatus::DISABLED);
	}

	JsonNode original;
	original["activePreset"].String() = "personal";
	auto & personal = original["presets"]["personal"];
	personal["mods"].Vector().emplace_back("vcmi");
	personal["mods"].Vector().emplace_back("core");
	personal["mods"].Vector().emplace_back(privateRoot);
	personal["settings"][privateRoot]["units"].Bool() = true;
	original["presets"]["alternate"] = personal;
	original["presets"]["alternate"]["settings"][privateRoot]["units"].Bool() = false;
	if(rootId != "lan-ci-fixture")
		original["presets"]["alternate"]["mods"].Vector().emplace_back("lan-ci-fixture");
	const int sessions = verifyStagedJoin && !reuseProfile ? 2 : 1;
	for(int round = 0; round < sessions; ++round)
	{
		SCOPED_TRACE(round);
		std::string originalBytes = original.toCompactString();
		if(round != 0 || reuseProfile)
		{
			ASSERT_TRUE(fs::is_regular_file(modSettings));
			ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(modSettings)));
			std::ifstream input(modSettings, std::ios::binary);
			ASSERT_TRUE(input.good());
			originalBytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
			const JsonNode restored(originalBytes.data(), originalBytes.size(), "Recovered Linux LAN settings");
			ASSERT_TRUE(restored["lanSession"].isNull());
			ASSERT_EQ(restored["activePreset"].String(), "personal");
			ASSERT_EQ(restored["presets"].toCompactString(), original["presets"].toCompactString());
			original = restored;
			for(const auto & [id, sha] : staged)
			{
				ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(userData, id, sha));
				ASSERT_TRUE(LanModPackageStage::stageVerifiedArchive(userData, id, sha));
			}
		}
		JsonNode session = original;
		LanModSessionState::begin(session);
		// Use the production cached-join preflight before each actual client
		// relaunch, including roots with multiple required submods.
		const auto prepared = LanModPackageStage::prepareCachedHostPlan(hostStatuses, hostArchives, installedMods, userData);
		ASSERT_TRUE(prepared);
		ASSERT_EQ(prepared->staged, staged);
		if(!localRoot.empty())
		{
			ASSERT_TRUE(prepared->plan.activate.contains(localRoot));
			ASSERT_FALSE(prepared->staged.contains(localRoot));
		}
		ASSERT_TRUE(prepared->plan.downloadOrUpdate.empty());
		ASSERT_TRUE(prepared->plan.reuseCachedArchive.empty());
		LanModSessionState::applyStagedPlan(session, prepared->plan, prepared->staged);
		LanModSessionState::setRejoinTarget(session, selectedHost);
		const std::string token = LanRelaunchToken::generate();
		LanModSessionState::prepareControlledRelaunch(session, token);
		if(round == 0 && !reuseProfile)
			ASSERT_TRUE(AtomicModSettings::replace(modSettings, originalBytes));
		ASSERT_TRUE(LanModRecoveryJournal::persist(modSettings, originalBytes));
		ASSERT_TRUE(AtomicModSettings::replace(modSettings, session.toCompactString()));

		const fs::path resumedLog = sandbox / (reuseProfile ? "replacement-controlled.log" : round == 0 ? "controlled.log" : "repeat-controlled.log");
		const fs::path recoveryLog = sandbox / (reuseProfile ? "replacement-recovered.log" : round == 0 ? "recovered.log" : "repeat-recovered.log");
		const auto launch = [=](bool controlled, const fs::path & output) -> pid_t
		{
			const pid_t child = ::fork();
			if(child == 0)
			{
				if(::setenv("XDG_CONFIG_HOME", configHome.c_str(), 1) != 0
					|| ::setenv("XDG_DATA_HOME", dataHome.c_str(), 1) != 0
					|| ::setenv("XDG_CACHE_HOME", (sandbox / "cache").c_str(), 1) != 0)
					::_exit(126);
				::setenv("SDL_VIDEODRIVER", "dummy", 1);
				::setenv("SDL_AUDIODRIVER", "dummy", 1);
				FILE * log = std::freopen(output.c_str(), "w", stdout);
				if(!log || ::dup2(::fileno(log), STDERR_FILENO) < 0)
					::_exit(126);
				if(controlled)
					::execl(executable.c_str(), executable.c_str(), "--headless", "--nointro",
						"--lan-relaunch-token", token.c_str(), static_cast<char *>(nullptr));
				else
					::execl(executable.c_str(), executable.c_str(), "--headless", "--nointro",
						static_cast<char *>(nullptr));
				::_exit(127);
			}
			return child;
		};
		const auto logContains = [](const fs::path & path, const std::string & needle)
		{
			std::ifstream file(path, std::ios::binary);
			if(!file)
				return false;
			const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
			return content.find(needle) != std::string::npos;
		};
		const auto settingsState = [modSettings]() -> std::optional<JsonNode>
		{
			try
			{
				std::ifstream file(modSettings, std::ios::binary);
				const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
				return JsonNode(bytes.data(), bytes.size(), "real staged LAN client settings");
			}
			catch(const std::exception &)
			{
				return std::nullopt; // A separate process may be replacing the file.
			}
		};
		const auto waitFor = [](pid_t & pid, const std::function<bool()> & predicate)
		{
			for(int attempt = 0; attempt < 160; ++attempt)
			{
				if(predicate())
					return true;
				int status = 0;
				if(::waitpid(pid, &status, WNOHANG) == pid)
				{
					pid = -1;
					return predicate();
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(25));
			}
			return false;
		};

		first = launch(true, resumedLog);
		ASSERT_GT(first, 0);
		const bool loaded = waitFor(first, [&]()
		{
			const auto state = settingsState();
			if(!state)
				return false;
			const JsonNode & current = *state;
			const auto & activeMods = current["presets"][LanModSessionState::temporaryPresetName()]["mods"];
			const bool localActivated = localRoot.empty() || (activeMods.isVector()
				&& std::find(activeMods.Vector().begin(), activeMods.Vector().end(), JsonNode(localRoot)) != activeMods.Vector().end()
				&& (!fullGameData || logContains(resumedLog, "Loading mod: OK (" + localRoot + ")")));
			return localActivated && (*state)["activePreset"].isString()
				&& (*state)["activePreset"].String() == LanModSessionState::temporaryPresetName()
				&& (*state)["lanSession"]["relaunchToken"].isNull()
				&& (*state)["presets"]["alternate"].toCompactString() == original["presets"]["alternate"].toCompactString()
				&& std::all_of(staged.begin(), staged.end(), [&](const auto & entry)
				{
					return logContains(resumedLog, "Mounted verified LAN host mod: " + entry.first)
						&& (!fullGameData || logContains(resumedLog, "Loading mod: OK (" + entry.first + ")"));
				})
				&& (!fullGameData || ((!staged.contains("lan-ci-extra")
					|| logContains(resumedLog, "Loading mod: OK (lan-ci-extra.units)"))
					&& (!downloadedUserData.empty() || logContains(resumedLog, "Loading mod: OK (" + rootId + ".wanted)"))));
		});
		stop(first);
		std::ifstream controlledOutput(resumedLog, std::ios::binary);
		const std::string controlledLog((std::istreambuf_iterator<char>(controlledOutput)),
			std::istreambuf_iterator<char>());
		ASSERT_TRUE(loaded) << "Controlled vcmiclient failed to mount the cached host mod (or parse it with complete game data)"
			<< "\nControlled process output:\n" << controlledLog.substr(0, 16384);
		if(!localRoot.empty())
			EXPECT_FALSE(logContains(resumedLog, "Mounted verified LAN host mod: " + localRoot));
		EXPECT_FALSE(logContains(resumedLog, "Loading mod: OK (" + privateRoot + ")"));
		EXPECT_FALSE(logContains(resumedLog, "Loading mod: OK (" + privateSubmod + ")"));
		if(downloadedUserData.empty())
			EXPECT_FALSE(logContains(resumedLog, "Loading mod: OK (" + rootId + ".unwanted)"));

		// Use the endpoint and approved offer persisted by the controlled client
		// startup while its temporary preset is still selected, before recovery.
		const auto stagedSettings = settingsState();
		ASSERT_TRUE(stagedSettings.has_value());
		const auto persistedTarget = LanModSessionState::getRejoinTarget(*stagedSettings);
		ASSERT_TRUE(persistedTarget.has_value());
		EXPECT_EQ(persistedTarget->hostname, selectedHost.hostname);
		EXPECT_EQ(persistedTarget->port, selectedHost.port);
		EXPECT_EQ(persistedTarget->previewCapability, selectedHost.previewCapability);
		EXPECT_EQ(persistedTarget->playerNames, selectedHost.playerNames);
		EXPECT_EQ(persistedTarget->loadGame, selectedHost.loadGame);
		EXPECT_EQ(persistedTarget->approvedHostModsSha256, selectedHost.approvedHostModsSha256);
		if(verifyStagedJoin)
			ASSERT_NO_FATAL_FAILURE(verifyStagedJoin(*persistedTarget));

		const auto recover = [=]()
		{
			// A crashed client must recover exactly the previous preset on the next
			// ordinary startup. The ZIP stays cached, but must no longer be mounted.
			pid_t second = launch(false, recoveryLog);
			const auto stopRecovery = vstd::makeScopeGuard([&]() { stop(second); });
			ASSERT_GT(second, 0);
			const bool recovered = waitFor(second, [&]()
			{
				const auto state = settingsState();
				// The restored settings become visible before startup discards the backup.
				// Do not kill the recovering client in that window: the next session
				// must be able to create a fresh recovery journal.
				return state && (*state)["lanSession"].isNull()
					&& (*state)["activePreset"].isString() && (*state)["activePreset"].String() == "personal"
					&& (*state)["presets"].toCompactString() == original["presets"].toCompactString()
					&& !fs::exists(LanModRecoveryJournal::pathForSettings(modSettings))
					&& (!fullGameData || (logContains(recoveryLog, "Loading mod: OK (" + privateRoot + ")")
						&& logContains(recoveryLog, "Loading mod: OK (" + privateSubmod + ")")));
			});
			stop(second);
			ASSERT_TRUE(recovered) << "Ordinary vcmiclient startup failed to restore the original preset and discard its recovery journal";
			ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(modSettings)));
			if(!localRoot.empty())
			{
				EXPECT_FALSE(logContains(recoveryLog, "Loading mod: OK (" + localRoot + ")"));
				EXPECT_TRUE(fs::is_regular_file(userData / "Mods" / localRoot / "mod.json"));
			}
			for(const auto & [id, sha] : staged)
			{
				EXPECT_FALSE(logContains(recoveryLog, "Mounted verified LAN host mod: " + id));
				EXPECT_FALSE(logContains(recoveryLog, "Loading mod: OK (" + id + ")"));
				EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(userData, id, sha));
				EXPECT_FALSE(fs::exists(userData / "Mods" / id));
			}
			if(staged.contains("lan-ci-extra"))
				EXPECT_FALSE(logContains(recoveryLog, "Loading mod: OK (lan-ci-extra.units)"));
		};
		if(deferredRecovery && round == sessions - 1)
		{
			// The headless match peer will use the persisted target; leave this
			// exact client journal pending until the peer observes host loss.
			ASSERT_TRUE(fs::is_regular_file(LanModRecoveryJournal::pathForSettings(modSettings)));
			*deferredRecovery = recover;
		}
		else
			ASSERT_NO_FATAL_FAILURE(recover());
	}

}

TEST(LanModSyncTest, RealDesktopClientMountsCachedHostZipThenRecoversPersonalPreset)
{
	const char * requiredMod = std::getenv("VCMI_LAN_TEST_REQUIRED_MOD");
	if(!requiredMod || std::string(requiredMod) != "lan-ci-fixture")
		GTEST_SKIP() << "Requires the public LAN CI fixture";
	if(!std::filesystem::is_regular_file(std::filesystem::current_path() / "vcmiclient"))
		GTEST_SKIP() << "Requires the linked desktop client";
	ASSERT_NO_FATAL_FAILURE(verifyDesktopClientMountAndRecovery("lan-ci-staged"));
}

#endif

TEST(LanModSyncTest, ArchiveDigestRejectsBytesBeyondDeclaredLimit)
{
	const auto archive = std::filesystem::temp_directory_path() /
		("vcmi-lan-hash-bound-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zip");
	const std::string payload(64 * 1024 + 1, 'x');
	{
		std::ofstream output(archive, std::ios::binary);
		output.write(payload.data(), static_cast<std::streamsize>(payload.size()));
	}

	const auto expected = ModArchiveDigest::sha256File(archive);
	ASSERT_TRUE(expected.has_value());
	EXPECT_EQ(ModArchiveDigest::sha256File(archive, payload.size()), expected);
	EXPECT_FALSE(ModArchiveDigest::sha256File(archive, payload.size() - 1));
	EXPECT_FALSE(ModArchiveDigest::sha256File(archive, 0));
	EXPECT_TRUE(ModArchiveDigest::matchesFileSha256(archive, *expected, payload.size()));
	EXPECT_FALSE(ModArchiveDigest::matchesFileSha256(archive, *expected, payload.size() - 1));

	std::filesystem::remove(archive);
}

TEST(LanModSyncTest, ComputesActualArchiveSHA256AcrossBlockBoundaries)
{
    EXPECT_EQ(ModArchiveDigest::Sha256{}.finish(),
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    ModArchiveDigest::Sha256 small;
    const std::string abc = "abc";
    small.update(abc.data(), abc.size());
    EXPECT_EQ(small.finish(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    ModArchiveDigest::Sha256 many;
    const std::string data(1000000, 'a');
    for(std::size_t pos = 0; pos < data.size(); pos += 17)
        many.update(data.data() + pos, std::min<std::size_t>(17, data.size() - pos));
    EXPECT_EQ(many.finish(), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(LanModSyncTest, VerifiesCachedArchiveFileBeforeReusingAndDetectsTampering)
{
    namespace fs = std::filesystem;
    const fs::path cacheFolder = fs::temp_directory_path() / ("vcmi-lan-hash-" + LanRelaunchToken::generate());
    fs::create_directories(cacheFolder);
    const fs::path archive = cacheFolder / "hota.zip";
    const std::string expected = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

    {
        std::ofstream output(archive, std::ios::binary);
        output << "abc";
    }
    const auto digest = ModArchiveDigest::sha256File(archive);
    EXPECT_TRUE(digest.has_value());
    EXPECT_TRUE(ModArchiveDigest::matchesFileSha256(archive, expected));
    if(digest)
    {
        const auto reusable = ModVerificationInfo::buildSyncPlan(
            {{"hota", ModVerificationStatus::NOT_INSTALLED}}, {{"hota", expected}}, {{"hota", *digest}});
        EXPECT_EQ(reusable.reuseCachedArchive, std::set<TModID>({"hota"}));
        EXPECT_TRUE(reusable.downloadOrUpdate.empty());
    }

    {
        std::ofstream output(archive, std::ios::binary | std::ios::trunc);
        output << "abd";
    }
    const auto changed = ModArchiveDigest::sha256File(archive);
    EXPECT_TRUE(changed.has_value());
    EXPECT_FALSE(ModArchiveDigest::matchesFileSha256(archive, expected));
    if(changed)
    {
        const auto transfer = ModVerificationInfo::buildSyncPlan(
            {{"hota", ModVerificationStatus::NOT_INSTALLED}}, {{"hota", expected}}, {{"hota", *changed}});
        EXPECT_EQ(transfer.downloadOrUpdate, std::set<TModID>({"hota"}));
        EXPECT_TRUE(transfer.reuseCachedArchive.empty());
    }

    EXPECT_FALSE(ModArchiveDigest::matchesFileSha256(archive, "not-a-sha256"));
    EXPECT_FALSE(ModArchiveDigest::sha256File(cacheFolder));
    EXPECT_FALSE(ModArchiveDigest::sha256File(cacheFolder / "missing.zip"));
    std::error_code error;
    fs::create_symlink(archive, cacheFolder / "linked.zip", error);
    if(!error)
        EXPECT_FALSE(ModArchiveDigest::sha256File(cacheFolder / "linked.zip"));
    fs::remove_all(cacheFolder, error);
}

#ifndef _WIN32
TEST(LanModSyncTest, PosixArchiveDigestPinsFileBeforePathReplacement)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-descriptor-" + LanRelaunchToken::generate());
    fs::create_directories(directory);
    const fs::path original = directory / "archive.zip";
    const fs::path moved = directory / "moved.zip";
    {
        std::ofstream output(original, std::ios::binary);
        output << "abc";
    }

    const int descriptor = ModArchiveDigest::detail::openRegularArchiveNoFollow(original);
    ASSERT_GE(descriptor, 0);
    fs::rename(original, moved);
    fs::create_symlink(moved, original);

    EXPECT_LT(ModArchiveDigest::detail::openRegularArchiveNoFollow(original), 0);
    EXPECT_FALSE(ModArchiveDigest::sha256File(original));
    char payload[3]{};
    EXPECT_EQ(::read(descriptor, payload, sizeof(payload)), static_cast<ssize_t>(sizeof(payload)));
    EXPECT_EQ(std::string(payload, sizeof(payload)), "abc");
    EXPECT_EQ(::close(descriptor), 0);
    EXPECT_EQ(ModArchiveDigest::sha256File(moved),
        std::optional<std::string>("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    const fs::path fifo = directory / "pipe.zip";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    EXPECT_LT(ModArchiveDigest::detail::openRegularArchiveNoFollow(fifo), 0);
    std::error_code error;
    fs::remove_all(directory, error);
}
#endif

#ifdef _WIN32
TEST(LanModSyncTest, WindowsArchiveDigestPinsHandleAcrossPathReplacement)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-win-digest-" + LanRelaunchToken::generate());
    fs::create_directories(directory);
    const fs::path original = directory / "archive.zip";
    const fs::path moved = directory / "moved.zip";
    {
        std::ofstream output(original, std::ios::binary);
        output << "abc";
    }

    const HANDLE handle = ModArchiveDigest::detail::openRegularArchiveNoFollow(original);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    std::error_code error;
    fs::rename(original, moved, error);
    if(error)
    {
        CloseHandle(handle);
        fs::remove_all(directory);
        FAIL() << "Cannot rename archive with pinned Windows read handle: " << error.message();
        return;
    }
    {
        std::ofstream output(original, std::ios::binary);
        output << "abd";
    }

    char payload[3]{};
    DWORD read = 0;
    EXPECT_TRUE(ReadFile(handle, payload, static_cast<DWORD>(sizeof(payload)), &read, nullptr));
    EXPECT_EQ(read, static_cast<DWORD>(sizeof(payload)));
    EXPECT_EQ(std::string(payload, sizeof(payload)), "abc");
    EXPECT_TRUE(CloseHandle(handle));
    EXPECT_EQ(ModArchiveDigest::sha256File(moved),
        std::optional<std::string>("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    EXPECT_FALSE(ModArchiveDigest::matchesFileSha256(original,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    fs::remove_all(directory, error);
}
#endif

TEST(LanModSyncTest, PersistentGuestPreflightReusesOnlyRehashedArchiveBytes)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-preflight-" + LanRelaunchToken::generate());
	const fs::path userData = directory / "user-data";
	const fs::path staged = directory / "staged.zip";
	const std::string digest = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
	fs::create_directories(directory);
	{
		std::ofstream file(staged, std::ios::binary);
		file << "abc";
	}

	const ModListVerificationStatus statuses = {{"hota", ModVerificationStatus::NOT_INSTALLED}};
	const ModArchiveHashes manifest = {{"hota", digest}};
	const auto missing = ModVerificationInfo::buildSyncPlanFromPersistentCache(statuses, manifest, userData);
	EXPECT_EQ(missing.downloadOrUpdate, std::set<TModID>({"hota"}));
	EXPECT_TRUE(missing.reuseCachedArchive.empty());

	const auto published = LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged);
	ASSERT_TRUE(published);
	const auto repeated = ModVerificationInfo::buildSyncPlanFromPersistentCache(statuses, manifest, userData);
	EXPECT_TRUE(repeated.downloadOrUpdate.empty());
	EXPECT_EQ(repeated.reuseCachedArchive, std::set<TModID>({"hota"}));

	// A matching installed but disabled mod needs activation only, not archive I/O.
	const auto installed = ModVerificationInfo::buildSyncPlanFromPersistentCache(
		{{"hota", ModVerificationStatus::DISABLED}}, {}, userData);
	EXPECT_TRUE(installed.downloadOrUpdate.empty());
	EXPECT_TRUE(installed.reuseCachedArchive.empty());
	EXPECT_EQ(installed.activate, std::set<TModID>({"hota"}));

	{
		std::ofstream file(*published, std::ios::binary | std::ios::trunc);
		file << "abd";
	}
	const auto tampered = ModVerificationInfo::buildSyncPlanFromPersistentCache(statuses, manifest, userData);
	EXPECT_EQ(tampered.downloadOrUpdate, std::set<TModID>({"hota"}));
	EXPECT_TRUE(tampered.reuseCachedArchive.empty());

	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, PersistentLanArchiveCacheReusesOnlyVerifiedContent)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-cache-" + LanRelaunchToken::generate());
    const fs::path userData = directory / "user-data";
    const fs::path staged = directory / "staged.zip";
    const std::string digest = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    fs::create_directories(directory);
    {
        std::ofstream file(staged, std::ios::binary);
        file << "abc";
    }

    EXPECT_FALSE(LanModArchiveCache::findVerifiedArchive(userData, "hota", digest));
    const auto published = LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged);
    ASSERT_TRUE(published);
    EXPECT_EQ(LanModArchiveCache::findVerifiedArchive(userData, "hota", digest), published);
    const auto verified = LanModArchiveCache::verifiedArchiveDigests(userData, {{"hota", digest}});
    const auto plan = ModVerificationInfo::buildSyncPlan(
        {{"hota", ModVerificationStatus::NOT_INSTALLED}}, {{"hota", digest}}, verified);
    EXPECT_TRUE(plan.downloadOrUpdate.empty());
    EXPECT_EQ(plan.reuseCachedArchive, std::set<TModID>({"hota"}));
    EXPECT_EQ(LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged), published);
    EXPECT_NE(LanModArchiveCache::archivePath(userData, "anothermod", digest), published);
    EXPECT_EQ(LanModArchiveCache::archivePath(userData, "hota", "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD"), published);
    EXPECT_FALSE(LanModArchiveCache::archivePath(userData, "hota.maps", digest));
    EXPECT_FALSE(LanModArchiveCache::archivePath(userData, "../unsafe", "invalid-digest"));

    // A changed staged file cannot replace the matching cached archive.
    {
        std::ofstream file(staged, std::ios::binary | std::ios::trunc);
        file << "abd";
    }
    EXPECT_FALSE(LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged));
    EXPECT_EQ(LanModArchiveCache::findVerifiedArchive(userData, "hota", digest), published);

    // Tampering with cached bytes invalidates the hit even when the name is unchanged.
    {
        std::ofstream file(*published, std::ios::binary | std::ios::trunc);
        file << "abd";
    }
    EXPECT_FALSE(LanModArchiveCache::findVerifiedArchive(userData, "hota", digest));
    {
        std::ofstream file(staged, std::ios::binary | std::ios::trunc);
        file << "abc";
    }
    EXPECT_FALSE(LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged));
    EXPECT_TRUE(LanModArchiveCache::verifiedArchiveDigests(userData, {{"hota", digest}}).empty());

    std::error_code cleanupError;
    fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, PersistentLanArchiveCacheRejectsOversizedAndNonRegularPackages)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-size-" + LanRelaunchToken::generate());
    fs::create_directories(directory);
    const fs::path small = directory / "small.zip";
    {
        std::ofstream file(small, std::ios::binary);
        file << "abc";
    }
    EXPECT_TRUE(LanModArchiveCache::isAllowedArchiveSize(small));
    EXPECT_FALSE(LanModArchiveCache::isAllowedArchiveSize(directory));
    EXPECT_FALSE(LanModArchiveCache::isAllowedArchiveSize(directory / "missing.zip"));

    // An empty file has a valid SHA-256 but is not a usable mod archive.
    const fs::path empty = directory / "empty.zip";
    {
        std::ofstream file(empty, std::ios::binary);
        ASSERT_TRUE(file.good());
    }
    EXPECT_EQ(fs::file_size(empty), 0U);
    EXPECT_FALSE(LanModArchiveCache::isAllowedArchiveSize(empty));
    const std::string emptyDigest = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    EXPECT_FALSE(LanModArchiveCache::publishVerifiedArchive(directory / "user-data", "hota", emptyDigest, empty));
    EXPECT_FALSE(LanModArchiveCache::findVerifiedArchive(directory / "user-data", "hota", emptyDigest));

#ifndef _WIN32
    // A sparse file tests the limit without writing gigabytes of content.
    const fs::path oversized = directory / "oversized.zip";
    {
        std::ofstream file(oversized, std::ios::binary);
        file.seekp(static_cast<std::streamoff>(LanModArchiveCache::maxArchiveBytes));
        file.put('\0');
        ASSERT_TRUE(file.good());
    }
    EXPECT_EQ(fs::file_size(oversized), LanModArchiveCache::maxArchiveBytes + 1);
    EXPECT_FALSE(LanModArchiveCache::isAllowedArchiveSize(oversized));
    EXPECT_FALSE(LanModArchiveCache::publishVerifiedArchive(directory / "user-data", "hota",
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", oversized));
#endif
    std::error_code cleanupError;
    fs::remove_all(directory, cleanupError);
}

TEST(LanModSyncTest, PersistentLanArchiveCacheRejectsLinkedCacheDirectory)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-link-" + LanRelaunchToken::generate());
    const fs::path userData = directory / "user-data";
    const fs::path staged = directory / "staged.zip";
    const fs::path redirected = directory / "outside";
    const std::string digest = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const auto expectedArchive = LanModArchiveCache::archivePath(userData, "hota", digest);
    ASSERT_TRUE(expectedArchive);
    const auto modDirectoryName = expectedArchive->parent_path().filename();
    const auto redirectedArchive = redirected / modDirectoryName / expectedArchive->filename();
    fs::create_directories(userData);
    fs::create_directories(redirectedArchive.parent_path());
    {
        std::ofstream file(staged, std::ios::binary);
        file << "abc";
    }
    {
        std::ofstream file(redirectedArchive, std::ios::binary);
        file << "abc";
    }

    // A matching archive outside userData must never count as a cache hit.
    std::error_code error;
    const fs::path cacheRoot = userData / "lan-mod-archives";
    fs::create_directory_symlink(redirected, cacheRoot, error);
    if(error)
    {
        fs::remove_all(directory, error);
        GTEST_SKIP() << "Directory symlinks unavailable on this filesystem";
    }
    EXPECT_FALSE(LanModArchiveCache::findVerifiedArchive(userData, "hota", digest));
    EXPECT_TRUE(LanModArchiveCache::verifiedArchiveDigests(userData, {{"hota", digest}}).empty());
    EXPECT_FALSE(LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged));
    EXPECT_EQ(fs::file_size(redirectedArchive), 3U);

    fs::remove(cacheRoot, error);
    ASSERT_FALSE(error);
    fs::create_directories(cacheRoot);
    fs::create_directory_symlink(redirectedArchive.parent_path(), cacheRoot / modDirectoryName, error);
    ASSERT_FALSE(error);
    EXPECT_FALSE(LanModArchiveCache::findVerifiedArchive(userData, "hota", digest));
    EXPECT_TRUE(LanModArchiveCache::verifiedArchiveDigests(userData, {{"hota", digest}}).empty());
    EXPECT_FALSE(LanModArchiveCache::publishVerifiedArchive(userData, "hota", digest, staged));

    std::error_code cleanupError;
    fs::remove_all(directory, cleanupError);
}


#ifdef _WIN32
TEST(LanModSyncTest, WindowsArchiveStagingCopyRejectsGrowthAndReparsePoints)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-windows-copy-" + LanRelaunchToken::generate());
    ASSERT_TRUE(fs::create_directories(directory));
    const fs::path staged = directory / "stage.zip";
    const fs::path accepted = directory / "accepted.zip";
    const fs::path tooSmall = directory / "too-small.zip";
    const fs::path existing = directory / "existing.zip";
    const std::string payload(64 * 1024 + 1, 'a');
    {
        std::ofstream output(staged, std::ios::binary);
        output.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }

    EXPECT_TRUE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, accepted, payload.size()));
    EXPECT_EQ(ModArchiveDigest::sha256File(accepted), ModArchiveDigest::sha256File(staged));
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, tooSmall, payload.size() - 1));
    EXPECT_LE(fs::file_size(tooSmall), payload.size() - 1);

    {
        std::ofstream output(existing, std::ios::binary);
        output << "private";
    }
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, existing, payload.size()));
    EXPECT_EQ(fs::file_size(existing), 7U);
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(
        directory, directory / "directory-copy.zip", payload.size()));

    std::error_code error;
    const fs::path linkedSource = directory / "linked-stage.zip";
    fs::create_symlink(staged, linkedSource, error);
    if(!error)
    {
        EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(
            linkedSource, directory / "linked-copy.zip", payload.size()));
        EXPECT_FALSE(fs::exists(directory / "linked-copy.zip"));
    }

    fs::remove_all(directory, error);
}
#endif

#ifndef _WIN32
TEST(LanModSyncTest, PersistentLanArchiveStagingCopyRejectsGrowthAndSymlinkRaces)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-bounded-copy-" + LanRelaunchToken::generate());
    ASSERT_TRUE(fs::create_directories(directory));
    const fs::path staged = directory / "stage.zip";
    const fs::path accepted = directory / "accepted.zip";
    const fs::path rejected = directory / "rejected.zip";
    const fs::path existing = directory / "existing.zip";
    const std::string payload(64 * 1024 + 1, 'a');
    {
        std::ofstream out(staged, std::ios::binary);
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }

    EXPECT_TRUE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, accepted, payload.size()));
    EXPECT_EQ(ModArchiveDigest::sha256File(accepted), ModArchiveDigest::sha256File(staged));
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, rejected, payload.size() - 1));
    EXPECT_LE(fs::file_size(rejected), payload.size() - 1);

    {
        std::ofstream out(existing, std::ios::binary);
        out << "private";
    }
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, existing, payload.size()));
    EXPECT_EQ(fs::file_size(existing), 7U);

    const fs::path linkedSource = directory / "linked-source.zip";
    fs::create_symlink(staged, linkedSource);
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(
        linkedSource, directory / "linked-copy.zip", payload.size()));
    EXPECT_FALSE(fs::exists(directory / "linked-copy.zip"));

    const fs::path linkedDestination = directory / "linked-destination.zip";
    const fs::path outside = directory / "outside.zip";
    fs::create_symlink(outside, linkedDestination);
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(staged, linkedDestination, payload.size()));
    EXPECT_FALSE(fs::exists(outside));

    const fs::path fifo = directory / "pipe.zip";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    EXPECT_FALSE(LanModArchiveCache::detail::copyStagedArchiveBounded(
        fifo, directory / "pipe-copy.zip", payload.size()));
    EXPECT_FALSE(fs::exists(directory / "pipe-copy.zip"));

    std::error_code error;
    fs::remove_all(directory, error);
}
#endif

#if defined(__linux__) && defined(SYS_renameat2)
TEST(LanModSyncTest, LanPublicationUsesNoReplaceRenameWhereSupported)
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-noreplace-" + LanRelaunchToken::generate());
	ASSERT_TRUE(fs::create_directories(directory));
	const fs::path probe = directory / "probe";
	const fs::path moved = directory / "probe-moved";
	std::ofstream(probe) << "probe";
	if(::syscall(SYS_renameat2, AT_FDCWD, probe.c_str(), AT_FDCWD, moved.c_str(), 1U) != 0)
	{
		fs::remove_all(directory);
		GTEST_SKIP() << "Filesystem does not support RENAME_NOREPLACE";
	}

	const fs::path staged = directory / "download.part";
	const fs::path archive = directory / "archive.zip";
	std::ofstream(staged) << "download";
	ASSERT_TRUE(LanModArchiveCache::detail::publishWithoutReplacing(staged, archive));
	// A hard-link publication leaves the source in place until the caller cleans it up.
	EXPECT_FALSE(fs::exists(staged));
	std::ofstream(staged) << "different";
	EXPECT_FALSE(LanModArchiveCache::detail::publishWithoutReplacing(staged, archive));
	EXPECT_TRUE(fs::exists(staged));
	std::ifstream saved(archive);
	EXPECT_EQ(std::string(std::istreambuf_iterator<char>(saved), {}), "download");

	const fs::path settings = directory / "modSettings.json";
	ASSERT_TRUE(LanModRecoveryJournal::persist(settings, "original"));
	EXPECT_THROW(LanModRecoveryJournal::persist(settings, "replacement"), fs::filesystem_error);
	EXPECT_EQ(LanModRecoveryJournal::load(settings), "original");
	std::error_code cleanupError;
	fs::remove_all(directory, cleanupError);
}
#endif

TEST(LanModSyncTest, PersistentLanArchivePublishNeverReplacesRacingWriter)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-publish-" + LanRelaunchToken::generate());
    fs::create_directories(directory);
    const fs::path first = directory / "first.part";
    const fs::path second = directory / "second.part";
    const fs::path destination = directory / "archive.zip";
    {
        std::ofstream out(first, std::ios::binary);
        out << "original";
    }
    {
        std::ofstream out(second, std::ios::binary);
        out << "replacement";
    }

    // Emulate another writer publishing after the initial destination-exists check.
    ASSERT_TRUE(LanModArchiveCache::detail::publishWithoutReplacing(first, destination));
    EXPECT_FALSE(LanModArchiveCache::detail::publishWithoutReplacing(second, destination));
    {
        std::ifstream in(destination, std::ios::binary);
        std::string saved;
        std::getline(in, saved);
        EXPECT_EQ(saved, "original");
    }
    EXPECT_TRUE(fs::exists(second));

    // When multiple verified writers finish together, precisely one archive wins.
    constexpr int writers = 8;
    std::atomic<int> published{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    const fs::path sharedDestination = directory / "raced.zip";
    for(int index = 0; index < writers; ++index)
    {
        const fs::path part = directory / ("racer-" + std::to_string(index) + ".part");
        {
            std::ofstream out(part, std::ios::binary);
            out << index;
        }
        workers.emplace_back([&, part]
        {
            while(!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            if(LanModArchiveCache::detail::publishWithoutReplacing(part, sharedDestination))
                published.fetch_add(1, std::memory_order_relaxed);
        });
    }
    start.store(true, std::memory_order_release);
    for(auto & worker : workers)
        worker.join();
    EXPECT_EQ(published.load(), 1);
    EXPECT_TRUE(fs::is_regular_file(sharedDestination));

    std::error_code cleanupError;
    fs::remove_all(directory, cleanupError);
}

#ifndef _WIN32
TEST(LanModSyncTest, PersistentLanArchiveSyncRejectsInvalidEntries)
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() / ("vcmi-lan-sync-" + LanRelaunchToken::generate());
    fs::create_directories(directory);
    const fs::path archive = directory / "staged.zip";
    {
        std::ofstream out(archive, std::ios::binary);
        out << "abc";
    }

    EXPECT_TRUE(LanModArchiveCache::detail::syncCacheEntry(archive, false));
    EXPECT_TRUE(LanModArchiveCache::detail::syncCacheEntry(directory, true));
    EXPECT_FALSE(LanModArchiveCache::detail::syncCacheEntry(archive, true));
    EXPECT_FALSE(LanModArchiveCache::detail::syncCacheEntry(directory, false));
    EXPECT_FALSE(LanModArchiveCache::detail::syncCacheEntry(directory / "missing.zip", false));

    std::error_code error;
    fs::create_symlink(archive, directory / "linked.zip", error);
    if(!error)
        EXPECT_FALSE(LanModArchiveCache::detail::syncCacheEntry(directory / "linked.zip", false));

    fs::remove_all(directory, error);
}
#endif


TEST(LanModSyncTest, ActualTestPresetRoundTripsInstalledOnlyRelaunchThroughDisk)
{
	// Use VCMI's real test mod-settings file, not an in-memory JSON copy.
	ModsPresetState before(true);
	const auto personalPresetName = before.getActivePreset();
	const auto personalPreset = before.exportCurrentPreset().toCompactString();
	const auto personalPresets = before.getAllPresets();
	const auto personalActive = before.getActiveMods();
	if(std::find(personalActive.begin(), personalActive.end(), "roe-demo") != personalActive.end())
		GTEST_SKIP() << "The RoE demo mod is already active in this test environment";

	// Retain a recovery path if an assertion or simulated relaunch fails.
	auto restoreTestPreset = vstd::makeScopeGuard([]()
	{
		try
		{
			ModsPresetState recovery(true);
			recovery.restoreLanSession();
		}
		catch(const std::exception & e)
		{
			ADD_FAILURE() << "Could not recover on-disk LAN test preset: " << e.what();
		}
	});

	ModSyncPlan plan;
	plan.activate.insert("roe-demo"); // shipped with VCMI, normally disabled
	EXPECT_TRUE(plan.downloadOrUpdate.empty());
	const LanRejoinTarget host{"127.0.0.1", 3030, true, {"LAN guest"}, false};
	before.prepareInstalledOnlyLanSession(plan, host);
	EXPECT_EQ(before.getActivePreset(), LanModSessionState::temporaryPresetName());
	const auto stagedMods = before.getActiveMods();
	EXPECT_NE(std::find(stagedMods.begin(), stagedMods.end(), "roe-demo"), stagedMods.end());

	const auto token = LanRelaunchToken::generate();
	before.prepareControlledRelaunch(token);
	ModsPresetState restarted(true, token);
	EXPECT_EQ(restarted.getActivePreset(), LanModSessionState::temporaryPresetName());
	const auto resume = restarted.consumeLanRejoinTarget();
	EXPECT_TRUE(resume.has_value());
	if(resume)
	{
		EXPECT_EQ(resume->hostname, host.hostname);
		EXPECT_EQ(resume->port, host.port);
		EXPECT_EQ(resume->playerNames, host.playerNames);
	}
	const auto activeAfterRestart = restarted.getActiveMods();
	EXPECT_NE(std::find(activeAfterRestart.begin(), activeAfterRestart.end(), "roe-demo"), activeAfterRestart.end());

	restarted.restoreLanSession();
	ModsPresetState restored(true);
	EXPECT_EQ(restored.getActivePreset(), personalPresetName);
	EXPECT_EQ(restored.exportCurrentPreset().toCompactString(), personalPreset);
	EXPECT_EQ(restored.getAllPresets(), personalPresets);
	EXPECT_EQ(restored.getActiveMods(), personalActive);
}

static std::size_t countLanPlayableStartingHeroes(const CGameState & gameState)
{
	std::size_t ready = 0;
	for(int player = 0; player < 3; ++player)
	{
		const auto * hero = gameState.getMap().getHero(HeroTypeID(player));
		if(hero && hero->getOwner() == PlayerColor(player) && hero->hasStackAtSlot(SlotID(0)))
			++ready;
	}
	return ready;
}

TEST(LanModSyncTest, RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview)
{
	// The workflow launches a separate real vcmiserver. No stub host is used.
	const char * portText = std::getenv("VCMI_LAN_TEST_SERVER_PORT");
	if(!portText)
		GTEST_SKIP() << "Requires an independent vcmiserver process";
	const int port = std::stoi(portText);
	ASSERT_GT(port, 0);
	ASSERT_LE(port, 65535);
	const char * hostText = std::getenv("VCMI_LAN_TEST_SERVER_HOST");
	const std::string hostAddress = hostText && *hostText ? hostText : "127.0.0.1";

	auto network = INetworkHandler::createHandler();
	struct TurnConfirmation
	{
		uint32_t nextRequest = 100;
		std::optional<QuestionID> pending;
		std::set<uint32_t> accepted;
		bool rejected = false;
		bool deferred = false;

		void submit(GameConnection & peer, PlayerColor color)
		{
			ASSERT_TRUE(pending.has_value());
			QuestionAnswer answer(*pending, 0);
			answer.player = color;
			answer.requestID = nextRequest++;
			pending.reset();
			peer.sendPack(answer);
		}

		void receive(const PlayerStartsTurn & turn, GameConnection & peer, const std::optional<PlayerColor> & ownColor)
		{
			if(!ownColor || turn.player != *ownColor || !turn.questionID.hasValue())
				return;
			ASSERT_FALSE(pending.has_value());
			pending = turn.questionID;
			if(!deferred)
				submit(peer, *ownColor);
		}

		void acknowledge(const PackageApplied & applied)
		{
			if(applied.requestID < 100 || applied.requestID >= nextRequest)
				return;
			if(applied.result)
				accepted.insert(applied.requestID);
			else
				rejected = true;
		}
	};

	struct HostClient final : INetworkClientListener
	{
		NetworkConnectionPtr connection;
		std::unique_ptr<GameConnection> peer;
		std::string error;
		bool joined = false;
		bool disconnected = false;
		std::size_t startPreparations = 0;
		std::optional<unsigned char> lastLoadProgress;
		std::optional<unsigned char> loadProgressAtStart;
		std::size_t lobbyMessages = 0;
		bool receivedInitializedStart = false;
		std::set<std::string> initializedHumanPlayers;
		std::size_t initializedPlayableHeroes = 0;
		std::shared_ptr<CGameState> activeGameState;
		std::set<PlayerColor> notifiedGameplayTurns;
		std::set<PlayerColor> completedGameplayTurns;
		std::set<ui32> observedGameplayDays;
		std::map<PlayerColor, bool> gameplayOutcomes;
		std::map<PlayerColor, unsigned> gameplayTurnStarts;
		std::optional<PlayerColor> ownedGameplayColor;
		TurnConfirmation turnConfirmation;
		std::map<PlayerColor, TurnTimerInfo> observedTurnTimers;
		std::vector<std::pair<PlayerColor, std::string>> observedChat;
		std::optional<bool> endTurnAccepted;
		std::map<int, bool> heroMoveResults;
		std::optional<int3> lastSuccessfulHeroDestination;
		std::map<ObjectInstanceID, int3> successfulHeroDestinations;
		std::vector<std::string> observedGuestNames;

		void onConnectionFailed(const std::string & reason) override { error = reason; }
		void onConnectionEstablished(const NetworkConnectionPtr & ready) override
		{
			connection = ready;
			peer = std::make_unique<GameConnection>(ready);
			peer->enterLobbyConnectionMode();
			LobbyClientConnected join;
			join.uuid = "00000000-0000-4000-8000-000000000001";
			join.names = {"LAN integration host"};
			join.mode = EStartMode::NEW_GAME;
			peer->sendPack(join);
		}
		void onDisconnected(const NetworkConnectionPtr &, const std::string & reason) override
		{
			disconnected = true;
			if(!joined)
				error = reason;
		}
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & bytes) override
		{
			auto packet = peer->retrievePack(bytes);
			if(dynamic_cast<LobbyPrepareStartGame *>(packet.get()))
			{
				++startPreparations;
				lastLoadProgress.reset();
				return;
			}
			if(const auto * progress = dynamic_cast<LobbyLoadProgress *>(packet.get()))
			{
				lastLoadProgress = progress->progress;
				return;
			}
			if(dynamic_cast<LobbyShowMessage *>(packet.get()))
			{
				++lobbyMessages;
				return;
			}
			if(const auto * started = dynamic_cast<LobbyStartGame *>(packet.get()))
			{
				loadProgressAtStart = lastLoadProgress;
				receivedInitializedStart = started->initializedStartInfo && started->initializedGameState;
				if(receivedInitializedStart)
				{
					initializedHumanPlayers.clear();
					for(const auto & [color, player] : started->initializedStartInfo->playerInfos)
					{
						if(player.isControlledByHuman())
						{
							initializedHumanPlayers.insert(player.name);
							if(player.name == "LAN integration host")
								ownedGameplayColor = color;
						}
					}
					initializedPlayableHeroes = countLanPlayableStartingHeroes(*started->initializedGameState);
					activeGameState = started->initializedGameState;
					activeGameState->preInit(LIBRARY);
					peer->setCallback(*activeGameState);
				}
				return;
			}
			if(const auto * chat = dynamic_cast<PlayerMessageClient *>(packet.get()))
			{
				observedChat.emplace_back(chat->player, chat->text);
				return;
			}
			if(const auto * newDay = dynamic_cast<NewTurn *>(packet.get()))
			{
				observedGameplayDays.insert(newDay->day);
				return;
			}
			if(const auto * timer = dynamic_cast<TurnTimeUpdate *>(packet.get()))
			{
				observedTurnTimers.insert_or_assign(timer->player, timer->turnTimer);
				return;
			}
			if(const auto * turn = dynamic_cast<PlayerStartsTurn *>(packet.get()))
			{
				notifiedGameplayTurns.insert(turn->player);
				++gameplayTurnStarts[turn->player];
				turnConfirmation.receive(*turn, *peer, ownedGameplayColor);
				return;
			}
			if(const auto * ended = dynamic_cast<PlayerEndsTurn *>(packet.get()))
			{
				completedGameplayTurns.insert(ended->player);
				return;
			}
			if(const auto * outcome = dynamic_cast<PlayerEndsGame *>(packet.get()))
			{
				if(outcome->victoryLossCheckResult.victory() || outcome->victoryLossCheckResult.loss())
					gameplayOutcomes.insert_or_assign(outcome->player, outcome->victoryLossCheckResult.victory());
				return;
			}
			if(const auto * moved = dynamic_cast<TryMoveHero *>(packet.get()))
			{
				if(moved->result == TryMoveHero::SUCCESS)
				{
					lastSuccessfulHeroDestination = moved->end;
					successfulHeroDestinations.insert_or_assign(moved->id, moved->end);
				}
				return;
			}
			if(const auto * applied = dynamic_cast<PackageApplied *>(packet.get()))
			{
				if(ownedGameplayColor && applied->player == *ownedGameplayColor)
				{
					turnConfirmation.acknowledge(*applied);
					if(applied->requestID == 1)
						endTurnAccepted = applied->result;
					else if(applied->requestID >= 2 && applied->requestID <= 6)
						heroMoveResults.insert_or_assign(applied->requestID, applied->result);
				}
				return;
			}
			if(const auto * accepted = dynamic_cast<LobbyClientConnected *>(packet.get()))
			{
				// LobbyClientConnected is also broadcast when OTHER guests join.
				// Only the first response assigns this host's own connection ID.
				if(joined)
				{
					// Observe real guests accepted by the server, including the
					// independently launched graphical client after LAN relaunch.
					if(accepted->clientId != peer->connectionID)
						observedGuestNames.insert(observedGuestNames.end(), accepted->names.begin(), accepted->names.end());
					return;
				}
				if(accepted->clientId == GameConnectionID::INVALID)
				{
					error = "Real VCMI server returned an invalid host connection ID";
					return;
				}
				joined = true;
				peer->connectionID = accepted->clientId;
				peer->setSerializationVersion(accepted->version);
			}
		}
	} host;

	struct PreviewGuest final : INetworkClientListener
	{
		explicit PreviewGuest(bool optIn) : wantsModSync(optIn) {}
		bool wantsModSync;
		bool disconnected = false;
		std::string error;
		NetworkConnectionPtr connection;
		std::unique_ptr<GameConnection> peer;
		std::unique_ptr<CPack> response;

		void onConnectionFailed(const std::string & reason) override { error = reason; }
		void onConnectionEstablished(const NetworkConnectionPtr & ready) override
		{
			connection = ready;
			peer = std::make_unique<GameConnection>(ready);
			peer->enterLobbyConnectionMode();
			if(wantsModSync)
			{
				LobbyQueryModSync query;
				peer->sendPack(query);
			}
			else
			{
				LobbyQueryState query;
				peer->sendPack(query);
			}
		}
		void onDisconnected(const NetworkConnectionPtr &, const std::string & reason) override
		{
			disconnected = true;
			if(!response)
				error = reason;
		}
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & bytes) override
		{
			if(!response)
				response = peer->retrievePack(bytes);
		}
	};

	// A LAN preview can finish while the local host client is still starting.
	PreviewGuest beforeHost(true);
	network->connectToRemote(beforeHost, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	const auto * startingPreview = dynamic_cast<LobbyModSyncPreview *>(beforeHost.response.get());
	ASSERT_NE(startingPreview, nullptr);
	EXPECT_FALSE(startingPreview->acceptingPlayers);
	EXPECT_TRUE(startingPreview->participantNames.empty());
	beforeHost.connection->close();
	network->getContext().restart();
	network->getContext().run_for(std::chrono::seconds(2));

	// A guest may reconnect to download after the original host has restarted.
	// An archive-only registration must not claim the new server's host identity.
	struct EarlyArchiveGuest final : INetworkClientListener
	{
		NetworkConnectionPtr connection;
		std::unique_ptr<GameConnection> peer;
		bool disconnected = false;
		bool acknowledged = false;
		std::string error;

		void onConnectionFailed(const std::string & reason) override { error = reason; }
		void onConnectionEstablished(const NetworkConnectionPtr & ready) override
		{
			connection = ready;
			peer = std::make_unique<GameConnection>(ready);
			peer->enterLobbyConnectionMode();
			LobbyClientConnected join;
			join.uuid = "vcmi-lan-archive:00000000-0000-4000-8000-000000000009";
			join.mode = EStartMode::NEW_GAME;
			peer->sendPack(join);
		}
		void onDisconnected(const NetworkConnectionPtr &, const std::string &) override { disconnected = true; }
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & bytes) override
		{
			auto packet = peer->retrievePack(bytes);
			if(dynamic_cast<LobbyClientConnected *>(packet.get()))
				acknowledged = true;
		}
	} earlyArchive;

	network->getContext().restart();
	network->connectToRemote(earlyArchive, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(earlyArchive.error.empty()) << earlyArchive.error;
	ASSERT_NE(earlyArchive.connection, nullptr);
	EXPECT_TRUE(earlyArchive.disconnected) << "Archive-only guest must wait for the real host";
	EXPECT_FALSE(earlyArchive.acknowledged) << "Archive-only guest must not register as host";

	network->getContext().restart();
	network->connectToRemote(host, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(host.joined) << "Real VCMI host did not accept a lobby player: " << host.error;
	const auto originalHostId = host.peer->connectionID;

	// A guest that missed the initial UDP reply sees a legacy preview first.
	// Close the read-only connection and negotiate again before joining.
	PreviewGuest legacy(false);
	network->getContext().restart();
	network->connectToRemote(legacy, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(legacy.error.empty()) << legacy.error;
	ASSERT_NE(legacy.connection, nullptr);
	ASSERT_NE(dynamic_cast<LobbyModsCheck *>(legacy.response.get()), nullptr);
	ASSERT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacy.response.get()), nullptr);
	legacy.connection->close();

	// Use the same fresh UDP negotiation as the desktop preview refresh.
	// This also crosses the veth link in the isolated CI fixture.
	const bool negotiatedPreview = ServerDiscovery::probeHostPreview(hostAddress, static_cast<std::uint16_t>(port));
	ASSERT_TRUE(negotiatedPreview) << "Production host did not advertise LAN mod sync to a direct-IP guest";
	bool directPreview = false;
	if(port != 3030)
	{
		directPreview = ServerDiscovery::probeHostPreview(hostAddress, static_cast<std::uint16_t>(port), static_cast<std::uint16_t>(port));
		ASSERT_TRUE(directPreview) << "Production host did not advertise mod sync on its selected game port";
	}

	// Exercise the live discovery observer used by JoinScreen against the
	// independent production host. The isolated Linux subnet can also
	// deliver directed broadcast probes; other fixtures use unicast.
	NetworkContext discoveryContext;
	using Udp = boost::asio::ip::udp;
	Udp::resolver resolver(discoveryContext);
	const auto discoveryEndpoints = resolver.resolve(Udp::v4(), hostAddress, std::to_string(port));
	ASSERT_FALSE(discoveryEndpoints.empty());
	const auto discoveryTarget = discoveryEndpoints.begin()->endpoint();
	auto discoveryProbeTarget = discoveryTarget;
	const char * broadcastAddress = std::getenv("VCMI_LAN_TEST_DISCOVERY_BROADCAST");
	if(broadcastAddress)
		discoveryProbeTarget.address(boost::asio::ip::make_address_v4(broadcastAddress));
	std::optional<DiscoveredServer> discoveredHost;
	auto discovery = std::make_shared<ServerDiscovery>(discoveryContext,
		[&](const DiscoveredServer & entry)
		{
			if(entry.available && entry.address == discoveryTarget.address().to_string()
				&& entry.port == port && entry.lanModSyncPreview)
				discoveredHost = entry;
		}, discoveryProbeTarget);
	discovery->start();
	discoveryContext.run_for(std::chrono::seconds(2));
	discovery->abort();
	discoveryContext.restart();
	discoveryContext.poll();
	ASSERT_TRUE(discoveredHost.has_value()) << "The live guest discovery list did not find the independent host";
	// Match JoinScreen -> CSimpleJoinScreen: use the discovered endpoint and
	// recheck the advisory capability immediately before the TCP preview.
	const bool discoveredPreview = ServerDiscovery::probeHostPreview(discoveredHost->address, discoveredHost->port);
	ASSERT_TRUE(discoveredPreview);
	PreviewGuest optIn(discoveredPreview);

	network->getContext().restart();
	network->connectToRemote(optIn, discoveredHost->address, discoveredHost->port);
	network->getContext().run_for(std::chrono::seconds(4));

	ASSERT_TRUE(legacy.error.empty()) << legacy.error;
	ASSERT_TRUE(optIn.error.empty()) << optIn.error;
	const auto * legacyMods = dynamic_cast<LobbyModsCheck *>(legacy.response.get());
	const auto * syncedMods = dynamic_cast<LobbyModSyncPreview *>(optIn.response.get());
	ASSERT_NE(legacyMods, nullptr);
	ASSERT_NE(syncedMods, nullptr);
	EXPECT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacy.response.get()), nullptr);
	EXPECT_EQ(legacyMods->vcmiVersion, VCMI_VERSION_STRING);
	EXPECT_EQ(syncedMods->vcmiVersion, legacyMods->vcmiVersion);
	EXPECT_EQ(legacyMods->hostAccountDisplayName, "LAN integration host");
	EXPECT_EQ(syncedMods->hostAccountDisplayName, legacyMods->hostAccountDisplayName);
	EXPECT_EQ(legacyMods->participantNames, syncedMods->participantNames);
	ASSERT_EQ(legacyMods->participantNames.size(), 1);
	EXPECT_FALSE(legacyMods->mods.empty());
	EXPECT_EQ(syncedMods->mods.size(), legacyMods->mods.size());
	for(const auto & [id, mod] : legacyMods->mods)
	{
		const auto found = syncedMods->mods.find(id);
		ASSERT_NE(found, syncedMods->mods.end()) << id;
		EXPECT_EQ(found->second.version, mod.version);
		EXPECT_EQ(found->second.name, mod.name);
		EXPECT_EQ(mod.checksum, 0u) << id;
		if(id != ModScope::scopeBuiltin())
			EXPECT_NE(found->second.checksum, 0u) << id;
	}
	EXPECT_TRUE(syncedMods->acceptingPlayers);
	EXPECT_TRUE(host.observedGuestNames.empty()) << "Read-only legacy refresh registered a player";
	RecordProperty("legacyPreviewRefreshNegotiatedManifest", "passed");
	RecordProperty("discoveredEndpointLobbyManifest", "passed");
	if(broadcastAddress)
		RecordProperty("subnetBroadcastLobbyManifest", "passed");
	if(directPreview)
		RecordProperty("directGamePortLobbyManifest", "passed");

	// CI supplies a genuinely active, redistributable host gameplay mod which is
	// installed but disabled in the guest test preset. Do not infer a host
	// requirement from a locally selected mod that the host never advertised.
	const char * requiredMod = std::getenv("VCMI_LAN_TEST_REQUIRED_MOD");
	const char * secondMod = std::getenv("VCMI_LAN_TEST_SECOND_MOD");
	const char * secondSubmod = std::getenv("VCMI_LAN_TEST_SECOND_SUBMOD");
	if(secondMod)
	{
		const auto second = syncedMods->mods.find(secondMod);
		ASSERT_NE(second, syncedMods->mods.end()) << "Host active preset omitted its second mod";
		EXPECT_TRUE(second->second.impactsGameplay);
		const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(syncedMods->mods);
		ASSERT_NE(statuses.find(secondMod), statuses.end());
		EXPECT_EQ(statuses.at(secondMod), ModVerificationStatus::DISABLED);
		if(std::getenv("VCMI_LAN_TEST_FILE_BACKED_PREFLIGHT"))
		{
			// The CI host has its own copy of this file; only the disposable
			// guest's inactive mod is changed between read-only previews.
			ASSERT_EQ(std::string(secondMod), "lan-ci-extra");
			ASSERT_NE(second->second.checksum, 0u);
			const auto activeBefore = LIBRARY->modh->getActiveMods();
			ASSERT_FALSE(vstd::contains(activeBefore, std::string(secondMod)));
			ASSERT_TRUE(LIBRARY->modh->getModInfo(secondMod).getLocalConfig()["creatures"].isVector());
			const auto definition = std::filesystem::path(VCMIDirs::get().userDataPath().native())
				/ "Mods" / secondMod / "Content" / "config" / "lan-checksum.json";
			ASSERT_TRUE(std::filesystem::is_regular_file(definition));
			ASSERT_FALSE(std::filesystem::is_symlink(definition));
			std::string original;
			{
				std::ifstream input(definition, std::ios::binary);
				ASSERT_TRUE(input);
				original.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
			}
			ASSERT_EQ(original, "{}\n");
			const auto compatible = LIBRARY->modh->verifyLanModList(syncedMods->mods);
			ASSERT_EQ(compatible.at(secondMod), ModVerificationStatus::DISABLED);
			ASSERT_TRUE(ModVerificationInfo::matchesLanJoinPreparation({{secondMod, compatible.at(secondMod)}}, LanJoinPreparation::INSTALLED_ONLY));
			bool restoreNeeded = true;
			const auto restoreDefinition = vstd::makeScopeGuard([&]()
			{
				if(restoreNeeded)
					EXPECT_TRUE(AtomicModSettings::replace(definition, original));
			});
			ASSERT_TRUE(AtomicModSettings::replace(definition, R"({"lanChecksumProbe":{"attack":1}})"));
			const auto rejected = LIBRARY->modh->verifyLanModList(syncedMods->mods);
			EXPECT_EQ(rejected.at(secondMod), ModVerificationStatus::VERSION_MISMATCH);
			EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(rejected, LanJoinPreparation::INSTALLED_ONLY));
			EXPECT_FALSE(ModVerificationInfo::matchesLanJoinPreparation(rejected, LanJoinPreparation::DIRECT));
			EXPECT_FALSE(ModVerificationInfo::buildInstalledOnlyPlan(rejected));
			EXPECT_TRUE(ModVerificationInfo::hasPrivateLanModConflict(secondMod,
				rejected.at(secondMod), LIBRARY->modh->getAllMods()));
			ASSERT_TRUE(AtomicModSettings::replace(definition, original));
			restoreNeeded = false;
			const auto restored = LIBRARY->modh->verifyLanModList(syncedMods->mods);
			EXPECT_EQ(restored.at(secondMod), ModVerificationStatus::DISABLED);
			EXPECT_TRUE(ModVerificationInfo::matchesLanJoinPreparation({{secondMod, restored.at(secondMod)}}, LanJoinPreparation::INSTALLED_ONLY));
			EXPECT_EQ(LIBRARY->modh->getActiveMods(), activeBefore);
			RecordProperty("liveInactiveFileBackedChecksumPreview", "passed");
		}
	}
	if(secondSubmod)
	{
		ASSERT_NE(secondMod, nullptr);
		const auto child = syncedMods->mods.find(secondSubmod);
		ASSERT_NE(child, syncedMods->mods.end()) << "Real host preview omitted active gameplay submod";
		EXPECT_EQ(child->second.parent, secondMod);
		EXPECT_TRUE(child->second.impactsGameplay);

		const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(syncedMods->mods);
		ASSERT_NE(statuses.find(secondSubmod), statuses.end());
		EXPECT_EQ(statuses.at(secondSubmod), ModVerificationStatus::DISABLED);

		// Use the real host's advertised child ID and the guest's actual
		// compatibility result to prepare an installed-only LAN preset.
		const ModListVerificationStatus childOnly = {
			{secondSubmod, statuses.at(secondSubmod)}
		};
		const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(childOnly);
		ASSERT_TRUE(plan.has_value());
		EXPECT_TRUE(plan->activate.contains(secondSubmod));
		EXPECT_TRUE(plan->downloadOrUpdate.empty());
		EXPECT_TRUE(plan->reuseCachedArchive.empty());

		JsonNode guestPreset;
		guestPreset["activePreset"].String() = "personal";
		guestPreset["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
		guestPreset["presets"]["personal"]["mods"].Vector().emplace_back(secondMod);
		guestPreset["presets"]["personal"]["settings"][secondMod]["units"].Bool() = false;
		guestPreset["presets"]["other"]["mods"].Vector().emplace_back("vcmi");
		const auto originalPreset = guestPreset.toCompactString();
		LanModSessionState::begin(guestPreset);
		LanModSessionState::applyInstalledOnlyPlan(guestPreset, *plan);
		const JsonNode & temporary = guestPreset["presets"][LanModSessionState::temporaryPresetName()];
		EXPECT_TRUE(temporary["settings"][secondMod]["units"].Bool());
		EXPECT_FALSE(guestPreset["presets"]["personal"]["settings"][secondMod]["units"].Bool());
		EXPECT_TRUE(LanModSessionState::restore(guestPreset));
		EXPECT_EQ(guestPreset.toCompactString(), originalPreset);
	}
	if(requiredMod)
	{
		const auto required = syncedMods->mods.find(requiredMod);
		ASSERT_NE(required, syncedMods->mods.end()) << "Running host did not advertise the required LAN mod";
		EXPECT_TRUE(required->second.impactsGameplay);
		const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(syncedMods->mods);
		const auto requiredStatus = statuses.find(requiredMod);
		ASSERT_NE(requiredStatus, statuses.end());
		EXPECT_EQ(requiredStatus->second, ModVerificationStatus::DISABLED);
	}

	// A compatible guest must be able to join the same live server after
	// inspecting the opt-in host mod list. Preview-only sockets stay unregistered.
	struct JoinGuest final : INetworkClientListener
	{
		NetworkConnectionPtr connection;
		std::unique_ptr<GameConnection> peer;
		std::string error;
		std::string disconnectReason;
		bool joined = false;
		std::size_t startPreparations = 0;
		std::optional<unsigned char> lastLoadProgress;
		std::optional<unsigned char> loadProgressAtStart;
		std::size_t lobbyMessages = 0;
		bool receivedInitializedStart = false;
		std::set<std::string> initializedHumanPlayers;
		std::size_t initializedPlayableHeroes = 0;
		std::shared_ptr<CGameState> activeGameState;
		std::set<PlayerColor> notifiedGameplayTurns;
		std::set<PlayerColor> completedGameplayTurns;
		std::set<ui32> observedGameplayDays;
		std::map<PlayerColor, bool> gameplayOutcomes;
		std::optional<PlayerColor> ownedGameplayColor;
		TurnConfirmation turnConfirmation;
		std::map<PlayerColor, TurnTimerInfo> observedTurnTimers;
		std::vector<std::pair<PlayerColor, std::string>> observedChat;
		std::optional<bool> endTurnAccepted;
		std::map<int, bool> heroMoveResults;
		std::optional<int3> lastSuccessfulHeroDestination;
		std::map<ObjectInstanceID, int3> successfulHeroDestinations;
		bool archiveOnly = false;
		bool disconnected = false;
		std::size_t otherJoinNotifications = 0;
		std::set<GameConnectionID> departureNotifications;
		std::string uuid = "00000000-0000-4000-8000-000000000002";
		std::string playerName = "LAN integration guest";
		std::vector<std::string> additionalPlayerNames;
		std::unique_ptr<LobbyLanModArchiveChunk> archiveChunk;
		GameConnectionID assignedClientId = GameConnectionID::INVALID;
		GameConnectionID assignedHostId = GameConnectionID::INVALID;

		void onConnectionFailed(const std::string & reason) override { error = reason; }
		void onConnectionEstablished(const NetworkConnectionPtr & ready) override
		{
			connection = ready;
			peer = std::make_unique<GameConnection>(ready);
			peer->enterLobbyConnectionMode();
			LobbyClientConnected join;
			join.uuid = archiveOnly ? "vcmi-lan-archive:" + uuid : uuid;
			if(!archiveOnly)
			{
				join.names = {playerName};
				join.names.insert(join.names.end(), additionalPlayerNames.begin(), additionalPlayerNames.end());
			}
			join.mode = EStartMode::NEW_GAME;
			peer->sendPack(join);
		}
		void onDisconnected(const NetworkConnectionPtr &, const std::string & reason) override
		{
			disconnected = true;
			disconnectReason = reason;
			if(!joined)
				error = reason;
		}
		void onPacketReceived(const NetworkConnectionPtr &, const std::vector<std::byte> & bytes) override
		{
			auto packet = peer->retrievePack(bytes);
			if(dynamic_cast<LobbyPrepareStartGame *>(packet.get()))
			{
				++startPreparations;
				lastLoadProgress.reset();
				return;
			}
			if(const auto * progress = dynamic_cast<LobbyLoadProgress *>(packet.get()))
			{
				lastLoadProgress = progress->progress;
				return;
			}
			if(dynamic_cast<LobbyShowMessage *>(packet.get()))
			{
				++lobbyMessages;
				return;
			}
			if(const auto * started = dynamic_cast<LobbyStartGame *>(packet.get()))
			{
				loadProgressAtStart = lastLoadProgress;
				receivedInitializedStart = started->initializedStartInfo && started->initializedGameState;
				if(receivedInitializedStart)
				{
					initializedHumanPlayers.clear();
					for(const auto & [color, player] : started->initializedStartInfo->playerInfos)
					{
						if(player.isControlledByHuman())
						{
							initializedHumanPlayers.insert(player.name);
							if(player.name == playerName)
								ownedGameplayColor = color;
						}
					}
					initializedPlayableHeroes = countLanPlayableStartingHeroes(*started->initializedGameState);
					activeGameState = started->initializedGameState;
					activeGameState->preInit(LIBRARY);
					peer->setCallback(*activeGameState);
				}
				return;
			}
			if(const auto * chunk = dynamic_cast<LobbyLanModArchiveChunk *>(packet.get()))
			{
				archiveChunk = std::make_unique<LobbyLanModArchiveChunk>(*chunk);
				return;
			}
			if(const auto * chat = dynamic_cast<PlayerMessageClient *>(packet.get()))
			{
				observedChat.emplace_back(chat->player, chat->text);
				return;
			}
			if(const auto * newDay = dynamic_cast<NewTurn *>(packet.get()))
			{
				observedGameplayDays.insert(newDay->day);
				return;
			}
			if(const auto * timer = dynamic_cast<TurnTimeUpdate *>(packet.get()))
			{
				observedTurnTimers.insert_or_assign(timer->player, timer->turnTimer);
				return;
			}
			if(const auto * turn = dynamic_cast<PlayerStartsTurn *>(packet.get()))
			{
				notifiedGameplayTurns.insert(turn->player);
				turnConfirmation.receive(*turn, *peer, ownedGameplayColor);
				return;
			}
			if(const auto * ended = dynamic_cast<PlayerEndsTurn *>(packet.get()))
			{
				completedGameplayTurns.insert(ended->player);
				return;
			}
			if(const auto * outcome = dynamic_cast<PlayerEndsGame *>(packet.get()))
			{
				if(outcome->victoryLossCheckResult.victory() || outcome->victoryLossCheckResult.loss())
					gameplayOutcomes.insert_or_assign(outcome->player, outcome->victoryLossCheckResult.victory());
				return;
			}
			if(const auto * moved = dynamic_cast<TryMoveHero *>(packet.get()))
			{
				if(moved->result == TryMoveHero::SUCCESS)
				{
					lastSuccessfulHeroDestination = moved->end;
					successfulHeroDestinations.insert_or_assign(moved->id, moved->end);
				}
				return;
			}
			if(const auto * applied = dynamic_cast<PackageApplied *>(packet.get()))
			{
				if(ownedGameplayColor && applied->player == *ownedGameplayColor)
				{
					turnConfirmation.acknowledge(*applied);
					if(applied->requestID == 1)
						endTurnAccepted = applied->result;
					else if(applied->requestID >= 2 && applied->requestID <= 6)
						heroMoveResults.insert_or_assign(applied->requestID, applied->result);
				}
				return;
			}
			if(const auto * departed = dynamic_cast<LobbyClientDisconnected *>(packet.get()))
			{
				departureNotifications.insert(departed->clientId);
				return;
			}
			if(const auto * accepted = dynamic_cast<LobbyClientConnected *>(packet.get()))
			{
				// A downloader must not announce a phantom lobby guest to an
				// existing player or to another archive-only connection.
				if(joined)
				{
					if(accepted->clientId != assignedClientId)
						++otherJoinNotifications;
					return;
				}
				if(accepted->clientId == GameConnectionID::INVALID)
					return;
				assignedClientId = accepted->clientId;
				assignedHostId = accepted->hostClientId;
				peer->connectionID = accepted->clientId;
				peer->setSerializationVersion(accepted->version);
				joined = true;
			}
		}
	} guest;

	const auto approvedJoinFingerprint = ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives);
	// An otherwise identical offer with different gameplay content must not
	// authorize registration, even when the version and archive digests match.
	auto differentContent = syncedMods->mods;
	bool changedResolverRules = false;
#if (defined(__linux__) || defined(_WIN32)) && !defined(VCMI_MOBILE)
	if(requiredMod && secondMod && std::string(requiredMod) == "lan-ci-fixture"
		&& std::string(secondMod) == "lan-ci-extra" && !std::getenv("VCMI_LAN_TEST_GUI_CLIENT"))
	{
		// The independent CI host loads the same inline-only fixture as the
		// disabled local mod. Compare the actual TCP checksum before changing
		// a resolver rule in the guest's candidate configuration.
		const auto & localMod = LIBRARY->modh->getModInfo(requiredMod);
		const auto contentTypes = LIBRARY->modh->content->getContentTypeNames();
		ASSERT_FALSE(contentTypes.empty());
		JsonNode definitions;
		for(const auto & type : contentTypes)
		{
			ASSERT_FALSE(localMod.getLocalConfig()[type].isVector()) << type;
			definitions[type] = localMod.getLocalConfig()[type];
		}
		auto required = differentContent.find(requiredMod);
		ASSERT_NE(required, differentContent.end());
		ASSERT_EQ(localMod.getVersion(), required->second.version);
		const auto originalChecksum = CModHandler::calculateLanGameplayChecksum(definitions, contentTypes, localMod);
		ASSERT_EQ(originalChecksum, required->second.checksum) << "Host must advertise the loaded fixture checksum";
		const auto activeBefore = LIBRARY->modh->getActiveMods();
		ASSERT_FALSE(vstd::contains(activeBefore, std::string(requiredMod)));
		const auto compatiblePreview = LIBRARY->modh->verifyLanModList({{requiredMod, required->second}});
		ASSERT_EQ(compatiblePreview.at(requiredMod), ModVerificationStatus::DISABLED);
		ASSERT_FALSE(localMod.getSoftDependencies().contains(secondMod));
		JsonNode changedConfig = localMod.getLocalConfig();
		changedConfig["softDepends"].Vector().emplace_back(secondMod);
		const ModDescription changedMod(requiredMod, changedConfig, JsonNode());
		ASSERT_EQ(changedMod.getVersion(), localMod.getVersion());
		const auto changedChecksum = CModHandler::calculateLanGameplayChecksum(definitions, contentTypes, changedMod);
		ASSERT_NE(changedChecksum, originalChecksum);
		required->second.checksum = changedChecksum;
		const auto rejectedPreview = LIBRARY->modh->verifyLanModList({{requiredMod, required->second}});
		EXPECT_EQ(rejectedPreview.at(requiredMod), ModVerificationStatus::VERSION_MISMATCH);
		EXPECT_FALSE(ModVerificationInfo::buildInstalledOnlyPlan(rejectedPreview));
		auto legacyMod = required->second;
		legacyMod.checksum = 0;
		EXPECT_EQ(LIBRARY->modh->verifyLanModList({{requiredMod, legacyMod}}).at(requiredMod), ModVerificationStatus::DISABLED);
		EXPECT_EQ(LIBRARY->modh->getActiveMods(), activeBefore);
		changedResolverRules = true;
	}
#endif
	if(!changedResolverRules)
	{
		const auto fingerprintedMod = std::find_if(differentContent.begin(), differentContent.end(),
			[](const auto & entry){ return entry.second.checksum != 0; });
		ASSERT_NE(fingerprintedMod, differentContent.end());
		fingerprintedMod->second.checksum = fingerprintedMod->second.checksum == 1u ? 2u : 1u;
	}
	const auto differentFingerprint = ModVerificationInfo::fingerprintLanHostOffer(differentContent, syncedMods->archives);
	ASSERT_NE(differentFingerprint, approvedJoinFingerprint);
	JoinGuest changedContentGuest;
	changedContentGuest.playerName = "LAN changed gameplay content guest";
	changedContentGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
		+ differentFingerprint + ":00000000-0000-4000-8000-000000000033";
	network->getContext().restart();
	network->connectToRemote(changedContentGuest, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(changedContentGuest.disconnected);
	ASSERT_FALSE(changedContentGuest.joined);
	EXPECT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), changedContentGuest.playerName), 0);
	RecordProperty("changedGameplayChecksumRegistrationRejected", "passed");
	if(changedResolverRules)
		RecordProperty("liveResolverRulesChecksumRegistrationRejected", "passed");

	guest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix) + approvedJoinFingerprint + ":" + guest.uuid;
	network->getContext().restart();
	network->connectToRemote(guest, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(guest.joined) << "Real VCMI server rejected guest after compatible LAN preview: " << guest.error;
	EXPECT_NE(guest.assignedClientId, host.peer->connectionID);
	EXPECT_EQ(guest.assignedHostId, originalHostId);
	EXPECT_EQ(host.peer->connectionID, originalHostId) << "Guest-join notification changed the host's identity";

	// Read production host telemetry across cached and installed-only rejoins.
	// Other environments may omit the log; Linux CI makes this evidence mandatory.
	const char * hostLog = std::getenv("VCMI_LAN_TEST_HOST_LOG");
	const auto hostPayloadBytes = [&]()
	{
		std::ifstream log(hostLog);
		if(!log)
			throw std::runtime_error("Unable to read real LAN server payload log");
		std::uint64_t total = 0;
		std::string line;
		while(std::getline(log, line))
		{
			const auto marker = line.find("LAN archive payload:");
			if(marker == std::string::npos)
				continue;
			const auto size = line.find(" bytes=", marker);
			if(size == std::string::npos)
				throw std::runtime_error("Invalid LAN archive payload log");
			total += std::stoull(line.substr(size + 7));
		}
		return total;
	};

	// Keep the downloaded profile alive until the optional cache-backed match ends.
	const bool cacheMatchRequested = std::getenv("VCMI_LAN_TEST_CACHE_MATCH") != nullptr;
	const bool mixedMatchRequested = cacheMatchRequested && std::getenv("VCMI_LAN_TEST_MIXED_MATCH") != nullptr;
	const bool interruptActiveMatch = std::getenv("VCMI_LAN_TEST_INTERRUPT_ACTIVE_MATCH") != nullptr;
	const bool silentActiveMatch = std::getenv("VCMI_LAN_TEST_SILENT_ACTIVE_MATCH") != nullptr;
	ASSERT_TRUE(!silentActiveMatch || interruptActiveMatch);
#if !defined(__linux__) || defined(VCMI_MOBILE)
	ASSERT_FALSE(silentActiveMatch) << "Silent active-match fixture requires a disposable Linux host";
#endif
	if(interruptActiveMatch)
	{
#if defined(__linux__) && !defined(VCMI_MOBILE)
		ASSERT_TRUE(mixedMatchRequested);
		ASSERT_NE(std::getenv("VCMI_LAN_TEST_CACHE_MATCH_HOST_PID"), nullptr);
#elif defined(_WIN32) && !defined(VCMI_MOBILE)
		ASSERT_FALSE(cacheMatchRequested);
		ASSERT_NE(std::getenv("VCMI_LAN_TEST_WINDOWS_MATCH_HOST_PID"), nullptr);
#else
		FAIL() << "Active-turn host-loss fixture requires a disposable desktop host";
#endif
	}
	std::function<void()> recoverMixedMatch;
	std::optional<LanRejoinTarget> recoveredCacheMatchTarget;
	std::filesystem::path recoveredCacheMatchData;
	std::filesystem::path recoveredCacheMatchConfig;
	std::filesystem::path isolated;
	const auto cleanup = vstd::makeScopeGuard([&]()
	{
		if(!isolated.empty())
		{
			std::error_code error;
			std::filesystem::remove_all(isolated, error);
		}
	});

	// Ask the independently running production server for its shared ZIP.
	// This crosses the real host lobby permission gate and packet handler,
	// unlike the loopback transfer fixture above.
	if(requiredMod)
	{
		namespace fs = std::filesystem;
		const auto offered = syncedMods->archives.find(requiredMod);
		ASSERT_NE(offered, syncedMods->archives.end()) << "Host did not advertise its explicitly shared ZIP";
		const auto & archive = offered->second;
		ASSERT_GT(archive.bytes, 64U * 1024U);
		isolated = fs::temp_directory_path() / ("vcmi-real-host-zip-" + LanRelaunchToken::generate());
		ASSERT_TRUE(fs::create_directories(isolated));
		// Two independently registered guests fetch the same host ZIP in interleaved
		// chunks: one binds consent to the complete host offer, the other uses
		// the legacy archive UUID. Both use the production per-connection map,
		// rather than the in-process TCP fixture used by the other tests.
		JoinGuest firstTransfer;
		firstTransfer.archiveOnly = true;
		firstTransfer.uuid = "offer:" + approvedJoinFingerprint + ":00000000-0000-4000-8000-000000000004";
		JoinGuest secondGuest;
		JoinGuest resumedSecondGuest;
		JoinGuest returningTransfer;
		secondGuest.archiveOnly = true;
		secondGuest.uuid = "00000000-0000-4000-8000-000000000003";
		network->getContext().restart();
		network->connectToRemote(firstTransfer, hostAddress, static_cast<std::uint16_t>(port));
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(firstTransfer.joined) << "Real VCMI server refused first archive-only connection: " << firstTransfer.error;
		network->getContext().restart();
		network->connectToRemote(secondGuest, hostAddress, static_cast<std::uint16_t>(port));
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(secondGuest.joined) << "Real VCMI server refused second archive-only connection: " << secondGuest.error;
		EXPECT_NE(firstTransfer.assignedClientId, secondGuest.assignedClientId);
		EXPECT_NE(firstTransfer.assignedClientId, guest.assignedClientId);
		EXPECT_EQ(firstTransfer.assignedHostId, originalHostId);
		EXPECT_EQ(secondGuest.assignedHostId, originalHostId);
		EXPECT_EQ(guest.peer->connectionID, guest.assignedClientId)
			<< "Transfer connection's lobby broadcast changed the real guest's identity";
		EXPECT_EQ(guest.otherJoinNotifications, 0U)
			<< "Archive-only registration must not be announced as another player";
		EXPECT_EQ(firstTransfer.otherJoinNotifications, 0U)
			<< "A downloader must not receive unrelated lobby registrations";

		// A downloader can lose its connection after receiving the first chunk.
		// A new archive-only registration must be able to request the same data
		// without disrupting either ongoing transfer or the real player.
		JoinGuest interrupted;
		interrupted.archiveOnly = true;
		interrupted.uuid = "offer:" + approvedJoinFingerprint + ":00000000-0000-4000-8000-000000000005";
		network->getContext().restart();
		network->connectToRemote(interrupted, hostAddress, static_cast<std::uint16_t>(port));
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(interrupted.joined) << "Interrupted downloader could not register: " << interrupted.error;
		LobbyQueryLanModArchiveChunk firstRequest;
		firstRequest.rootId = requiredMod;
		firstRequest.sha256 = archive.sha256;
		firstRequest.offset = 0;
		interrupted.peer->sendPack(firstRequest);
		network->getContext().restart();
		network->getContext().run_for(std::chrono::seconds(2));
		ASSERT_NE(interrupted.archiveChunk, nullptr);
		ASSERT_TRUE(interrupted.archiveChunk->granted);
		ASSERT_FALSE(interrupted.archiveChunk->data.empty());
		const std::string expectedFirstChunk = interrupted.archiveChunk->data;
		interrupted.connection->close(); // No LobbyClientDisconnected packet.
		network->getContext().restart();
		network->getContext().run_for(std::chrono::seconds(2));
		EXPECT_FALSE(guest.departureNotifications.contains(interrupted.assignedClientId))
			<< "An interrupted downloader must not be announced as a departing player";

		JoinGuest retry;
		retry.archiveOnly = true;
		retry.uuid = interrupted.uuid;
		network->getContext().restart();
		network->connectToRemote(retry, hostAddress, static_cast<std::uint16_t>(port));
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(retry.joined) << "Interrupted downloader could not reconnect: " << retry.error;
		retry.peer->sendPack(firstRequest);
		network->getContext().restart();
		network->getContext().run_for(std::chrono::seconds(2));
		ASSERT_NE(retry.archiveChunk, nullptr);
		ASSERT_TRUE(retry.archiveChunk->granted);
		EXPECT_EQ(retry.archiveChunk->offset, 0);
		EXPECT_EQ(retry.archiveChunk->sha256, archive.sha256);
		EXPECT_EQ(retry.archiveChunk->data, expectedFirstChunk);
		retry.connection->close();
		network->getContext().restart();
		network->getContext().run_for(std::chrono::seconds(2));

		// Registered archive-only connections must not consume game player slots.
		PreviewGuest duringTransfer(true);
		network->getContext().restart();
		network->connectToRemote(duringTransfer, hostAddress, static_cast<std::uint16_t>(port));
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(duringTransfer.error.empty()) << duringTransfer.error;
		const auto * unchangedLobby = dynamic_cast<LobbyModSyncPreview *>(duringTransfer.response.get());
		ASSERT_NE(unchangedLobby, nullptr);
		EXPECT_EQ(unchangedLobby->participantNames.size(), 2);
		EXPECT_EQ(std::count(unchangedLobby->participantNames.begin(), unchangedLobby->participantNames.end(),
			"LAN integration host"), 1);
		EXPECT_EQ(std::count(unchangedLobby->participantNames.begin(), unchangedLobby->participantNames.end(),
			"LAN integration guest"), 1);
		duringTransfer.connection->close();

		std::vector<JoinGuest *> transferGuests{&firstTransfer, &secondGuest};
		const std::vector<fs::path> receivedPaths{isolated / "first.zip", isolated / "second.zip"};
		std::vector<fs::path> guestDataPaths{isolated / "guest-first" / "vcmi", isolated / "guest-second" / "vcmi"};
#if defined(_WIN32) && !defined(VCMI_MOBILE)
		const char * stagedConfig = std::getenv("VCMI_LAN_TEST_WINDOWS_STAGED_CONFIG");
		const char * stagedBin = std::getenv("VCMI_LAN_TEST_WINDOWS_STAGED_BIN");
		if(stagedConfig || stagedBin)
		{
			ASSERT_NE(stagedConfig, nullptr);
			ASSERT_NE(stagedBin, nullptr);
			guestDataPaths.front() = fs::path(stagedConfig).parent_path();
			ASSERT_TRUE(fs::is_directory(guestDataPaths.front()));
			ASSERT_FALSE(fs::exists(guestDataPaths.front() / "Mods" / requiredMod));
			ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(guestDataPaths.front(), requiredMod, archive.sha256));
		}
#endif
		std::vector<std::ofstream> outputs(transferGuests.size());
		std::vector<std::uint64_t> receivedBytes(transferGuests.size(), 0);
		for(std::size_t i = 0; i < transferGuests.size(); ++i)
		{
			outputs[i].open(receivedPaths[i], std::ios::binary);
			ASSERT_TRUE(outputs[i].good());
		}
		while(std::any_of(receivedBytes.begin(), receivedBytes.end(),
			[&](std::uint64_t count){ return count < archive.bytes; }))
		{
			// Issue each guest's next request before processing the network, so
			// both transfers really remain active against the same VCMI server.
			for(std::size_t i = 0; i < transferGuests.size(); ++i)
			{
				if(receivedBytes[i] == archive.bytes)
					continue;
				LobbyQueryLanModArchiveChunk request;
				request.rootId = requiredMod;
				request.sha256 = archive.sha256;
				request.offset = static_cast<std::int64_t>(receivedBytes[i]);
				transferGuests[i]->peer->sendPack(request);
			}
			network->getContext().restart();
			network->getContext().run_for(std::chrono::seconds(2));
			for(std::size_t i = 0; i < transferGuests.size(); ++i)
			{
				if(receivedBytes[i] == archive.bytes)
					continue;
				ASSERT_NE(transferGuests[i]->archiveChunk, nullptr)
					<< "Real VCMI host did not return guest " << i << "'s ZIP chunk";
				const auto & chunk = *transferGuests[i]->archiveChunk;
				ASSERT_TRUE(chunk.granted) << "Real VCMI host refused guest " << i;
				ASSERT_EQ(chunk.rootId, requiredMod);
				ASSERT_EQ(chunk.sha256, archive.sha256);
				ASSERT_EQ(chunk.offset, receivedBytes[i]);
				ASSERT_EQ(chunk.totalBytes, archive.bytes);
				ASSERT_FALSE(chunk.data.empty());
				ASSERT_LE(chunk.data.size(), 64U * 1024U);
				ASSERT_LE(chunk.data.size(), archive.bytes - receivedBytes[i]);
				outputs[i].write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
				ASSERT_TRUE(outputs[i].good());
				receivedBytes[i] += chunk.data.size();
				transferGuests[i]->archiveChunk.reset();
			}
		}
		const ModListVerificationStatus missing = {{requiredMod, ModVerificationStatus::NOT_INSTALLED}};
		const ModArchiveHashes expected = {{requiredMod, archive.sha256}};
		for(std::size_t i = 0; i < transferGuests.size(); ++i)
		{
			outputs[i].close();
			ASSERT_EQ(receivedBytes[i], archive.bytes);
			ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(
				guestDataPaths[i], requiredMod, archive.sha256, receivedPaths[i]));
			ASSERT_TRUE(LanModPackageStage::stageVerifiedArchive(
				guestDataPaths[i], requiredMod, archive.sha256));
			const auto nextJoin = ModVerificationInfo::buildSyncPlanFromPersistentCache(
				missing, expected, guestDataPaths[i]);
			EXPECT_TRUE(nextJoin.reuseCachedArchive.contains(requiredMod))
				<< "Guest " << i << " must reuse its own verified ZIP when rejoining";
			EXPECT_TRUE(nextJoin.downloadOrUpdate.empty());
		}

		// Reuse both archive-only TCP connections to fetch a different active
		// root from the SAME production host. This checks the real server's
		// transfer reset between packages, independent digest verification,
		// and a repeated join requiring zero bytes for BOTH cached roots.
		if(secondMod)
		{
			const auto secondOffer = syncedMods->archives.find(secondMod);
			ASSERT_NE(secondOffer, syncedMods->archives.end()) << "Second active mod was not shared";
			const auto & nextArchive = secondOffer->second;
			ASSERT_GT(nextArchive.bytes, 64U * 1024U);

			// Exercise the versioned native archive through the real server, not
			// only through the publisher's in-process test. The disposable Linux
			// host already published this root. Model a retained older publication
			// by preserving its current ZIP as the current variant and making the
			// base ZIP different. The active gameplay list itself is unchanged.
			fs::path nativeBase, nativeOrigin, nativeVariant;
			const auto nativeBaseBackup = isolated / "native-base-backup.zip";
			const auto nativeOriginBackup = isolated / "native-origin-backup.txt";
			bool restoreNative = false;
			bool createdNativeVariant = false;
			std::optional<std::string> previousNativeDigest;
			std::optional<std::string> previousNativeOffer;
			const auto restoreNativePublication = vstd::makeScopeGuard([&]()
			{
				if(!restoreNative)
					return;
				std::error_code error;
				fs::copy_file(nativeBaseBackup, nativeBase, fs::copy_options::overwrite_existing, error);
				EXPECT_FALSE(error) << "Cannot restore native host base ZIP: " << error.message();
				error.clear();
				fs::copy_file(nativeOriginBackup, nativeOrigin, fs::copy_options::overwrite_existing, error);
				EXPECT_FALSE(error) << "Cannot restore native origin: " << error.message();
				if(createdNativeVariant)
				{
					error.clear();
					fs::remove(nativeVariant, error);
					EXPECT_FALSE(error) << "Cannot remove disposable variant: " << error.message();
				}
			});
#ifndef _WIN32
			if(const char * allowRefresh = std::getenv("VCMI_LAN_TEST_SHARE_REFRESH");
				allowRefresh && std::string(allowRefresh) == "1" && std::string(secondMod) == "lan-ci-extra")
			{
				const char * configured = std::getenv("VCMI_LAN_TEST_HOST_SHARE_DIR");
				ASSERT_NE(configured, nullptr);
				ASSERT_NE(*configured, '\0');
				const fs::path shares(configured);
				const TModID root(secondMod);
				const auto currentFingerprint = ModVerificationInfo::fingerprintHostArchiveRoot(syncedMods->mods, root);
				nativeBase = shares / (root + ".zip");
				nativeOrigin = shares / (root + ".zip.native-origin");
				nativeVariant = shares / (root + "." + currentFingerprint + ".zip");
				ASSERT_FALSE(fs::exists(nativeVariant));
				std::string recordedFingerprint, recordedDigest;
				{
					std::ifstream origin(nativeOrigin, std::ios::binary);
					ASSERT_TRUE(std::getline(origin, recordedFingerprint));
					ASSERT_TRUE(std::getline(origin, recordedDigest));
				}
				ASSERT_EQ(recordedFingerprint, currentFingerprint);
				ASSERT_EQ(recordedDigest, nextArchive.sha256);
				ASSERT_TRUE(fs::copy_file(nativeBase, nativeBaseBackup));
				ASSERT_TRUE(fs::copy_file(nativeOrigin, nativeOriginBackup));
				restoreNative = true;
				ASSERT_TRUE(fs::copy_file(nativeBase, nativeVariant));
				createdNativeVariant = true;

				// The retained base must have different bytes so a regression
				// that still opens root.zip cannot satisfy the verified download.
				zipFile zip = zipOpen(nativeBase.string().c_str(), APPEND_STATUS_ADDINZIP);
				ASSERT_NE(zip, nullptr);
				const auto marker = root + "/assets/lan-previous-native-fixture.txt";
				const std::string previous = "Earlier native publication";
				const int opened = zipOpenNewFileInZip(zip, marker.c_str(), nullptr,
					nullptr, 0, nullptr, 0, nullptr, 0, 0);
				EXPECT_EQ(opened, ZIP_OK);
				if(opened == ZIP_OK)
				{
					EXPECT_EQ(zipWriteInFileInZip(zip, previous.data(), static_cast<unsigned int>(previous.size())), ZIP_OK);
					EXPECT_EQ(zipCloseFileInZip(zip), ZIP_OK);
				}
				ASSERT_EQ(zipClose(zip, nullptr), ZIP_OK);
				const auto oldDigest = ModArchiveDigest::sha256File(nativeBase, LanModArchiveCache::maxArchiveBytes);
				ASSERT_TRUE(oldDigest);
				ASSERT_NE(*oldDigest, nextArchive.sha256);
				auto oldMods = syncedMods->mods;
				ASSERT_TRUE(oldMods.contains(root));
				oldMods.at(root).version = CModVersion::fromString("1.0");
				const auto oldFingerprint = ModVerificationInfo::fingerprintHostArchiveRoot(oldMods, root);
				ASSERT_NE(oldFingerprint, currentFingerprint);
				// Simulate a returning guest with the previously approved native
				// version, not an empty cache. The other root is already verified.
				previousNativeDigest = *oldDigest;
				auto oldArchives = syncedMods->archives;
				oldArchives.at(root) = ModArchiveManifestEntry{*oldDigest, static_cast<std::int64_t>(fs::file_size(nativeBase))};
				previousNativeOffer = ModVerificationInfo::fingerprintLanHostOffer(oldMods, oldArchives);
				ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(guestDataPaths.front(), root, *oldDigest, nativeBase));
				ASSERT_TRUE(LanModPackageStage::stageVerifiedArchive(guestDataPaths.front(), root, *oldDigest));
				ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(guestDataPaths.front(), *previousNativeOffer));
				{
					std::ofstream origin(nativeOrigin, std::ios::binary | std::ios::trunc);
					origin << oldFingerprint << '\n' << *oldDigest << '\n';
					ASSERT_TRUE(origin.good());
				}

				PreviewGuest variantPreview(true);
				network->getContext().restart();
				network->connectToRemote(variantPreview, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(variantPreview.error.empty()) << variantPreview.error;
				const auto * variantLobby = dynamic_cast<LobbyModSyncPreview *>(variantPreview.response.get());
				ASSERT_NE(variantLobby, nullptr);
				ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(variantLobby->mods, variantLobby->archives),
					ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives));
				const auto currentOffer = ModVerificationInfo::fingerprintLanHostOffer(variantLobby->mods, variantLobby->archives);
				ASSERT_NE(currentOffer, *previousNativeOffer);
				EXPECT_FALSE(LanModArchiveCache::hasApprovedHostOffer(guestDataPaths.front(), currentOffer));
				const ModListVerificationStatus returningGuest = {
					{requiredMod, ModVerificationStatus::NOT_INSTALLED}, {root, ModVerificationStatus::NOT_INSTALLED}
				};
				const auto returningAvailability = ModVerificationInfo::inspectHostArchiveAvailability(
					returningGuest, variantLobby->archives, guestDataPaths.front());
				ASSERT_EQ(returningAvailability.at(requiredMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				ASSERT_EQ(returningAvailability.at(root), LanArchivePreviewState::OFFERED_BY_HOST);
				EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(returningAvailability, variantLobby->archives), nextArchive.bytes);
				EXPECT_FALSE(LanModPackageStage::prepareCachedHostPlan(returningGuest, variantLobby->archives, {}, guestDataPaths.front()));

				// A returning guest must renegotiate the changed offer before downloading.
				firstTransfer.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				JoinGuest previousTransfer;
				previousTransfer.archiveOnly = true;
				previousTransfer.uuid = "offer:" + *previousNativeOffer + ":00000000-0000-4000-8000-000000000004";
				network->getContext().restart();
				network->connectToRemote(previousTransfer, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(previousTransfer.disconnected);
				ASSERT_FALSE(previousTransfer.joined);
				ASSERT_EQ(previousTransfer.archiveChunk, nullptr);
				ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(guestDataPaths.front(), currentOffer));
				returningTransfer.archiveOnly = true;
				returningTransfer.uuid = "offer:" + currentOffer + ":00000000-0000-4000-8000-000000000004";
				network->getContext().restart();
				network->connectToRemote(returningTransfer, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(returningTransfer.joined) << returningTransfer.error;
				ASSERT_EQ(returningTransfer.assignedHostId, originalHostId);
				transferGuests.front() = &returningTransfer;
				variantPreview.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
			}
#endif

			// Interrupt the second guest after it verified the first root and
			// received only part of the second. Retry with negotiated consent
			// against a fresh host preview, keeping the already verified first root.
			LobbyQueryLanModArchiveChunk partialRequest;
			partialRequest.rootId = secondMod;
			partialRequest.sha256 = nextArchive.sha256;
			partialRequest.offset = 0;
			secondGuest.peer->sendPack(partialRequest);
			network->getContext().restart();
			network->getContext().run_for(std::chrono::seconds(2));
			ASSERT_NE(secondGuest.archiveChunk, nullptr);
			ASSERT_TRUE(secondGuest.archiveChunk->granted);
			ASSERT_EQ(secondGuest.archiveChunk->rootId, secondMod);
			ASSERT_EQ(secondGuest.archiveChunk->sha256, nextArchive.sha256);
			ASSERT_EQ(secondGuest.archiveChunk->offset, 0);
			ASSERT_FALSE(secondGuest.archiveChunk->data.empty());
			ASSERT_LT(secondGuest.archiveChunk->data.size(), nextArchive.bytes);
			const auto interruptedChunk = secondGuest.archiveChunk->data;
			secondGuest.connection->close();
			network->getContext().restart();
			network->getContext().run_for(std::chrono::milliseconds(250));
			ASSERT_TRUE(secondGuest.disconnected);

			PreviewGuest retryPreview(true);
			network->getContext().restart();
			network->connectToRemote(retryPreview, hostAddress, static_cast<std::uint16_t>(port));
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(retryPreview.error.empty()) << retryPreview.error;
			const auto * retryLobby = dynamic_cast<LobbyModSyncPreview *>(retryPreview.response.get());
			ASSERT_NE(retryLobby, nullptr);
			ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(retryLobby->mods, retryLobby->archives),
				ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives));
			const ModListVerificationStatus retryMissing = {
				{requiredMod, ModVerificationStatus::NOT_INSTALLED},
				{secondMod, ModVerificationStatus::NOT_INSTALLED}
			};
			const auto retryAvailability = ModVerificationInfo::inspectHostArchiveAvailability(
				retryMissing, retryLobby->archives, guestDataPaths[1]);
			ASSERT_EQ(retryAvailability.at(requiredMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
			ASSERT_EQ(retryAvailability.at(secondMod), LanArchivePreviewState::OFFERED_BY_HOST);
			ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(retryAvailability, retryLobby->archives),
				nextArchive.bytes);
			EXPECT_FALSE(guest.departureNotifications.contains(secondGuest.assignedClientId));
			retryPreview.connection->close();
			network->getContext().restart();
			network->getContext().run_for(std::chrono::milliseconds(250));
			ASSERT_TRUE(retryPreview.disconnected);

			resumedSecondGuest.archiveOnly = true;
			resumedSecondGuest.uuid = "offer:" + ModVerificationInfo::fingerprintLanHostOffer(retryLobby->mods, retryLobby->archives)
				+ ":" + secondGuest.uuid;
			network->getContext().restart();
			network->connectToRemote(resumedSecondGuest, hostAddress, static_cast<std::uint16_t>(port));
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(resumedSecondGuest.joined) << resumedSecondGuest.error;
			ASSERT_EQ(resumedSecondGuest.assignedHostId, originalHostId);
			transferGuests[1] = &resumedSecondGuest;

			std::vector<std::uint64_t> secondBytes(transferGuests.size(), 0);
			std::vector<fs::path> secondPaths{isolated / "second-root-first.zip",
				isolated / "second-root-second.zip"};
			std::vector<std::ofstream> secondOutputs(transferGuests.size());
			for(std::size_t i = 0; i < transferGuests.size(); ++i)
			{
				secondOutputs[i].open(secondPaths[i], std::ios::binary);
				ASSERT_TRUE(secondOutputs[i].good());
			}
			while(std::any_of(secondBytes.begin(), secondBytes.end(),
				[&](std::uint64_t count){ return count < nextArchive.bytes; }))
			{
				for(std::size_t i = 0; i < transferGuests.size(); ++i)
				{
					if(secondBytes[i] == nextArchive.bytes)
						continue;
					LobbyQueryLanModArchiveChunk request;
					request.rootId = secondMod;
					request.sha256 = nextArchive.sha256;
					request.offset = static_cast<std::int64_t>(secondBytes[i]);
					transferGuests[i]->peer->sendPack(request);
				}
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));
				for(std::size_t i = 0; i < transferGuests.size(); ++i)
				{
					if(secondBytes[i] == nextArchive.bytes)
						continue;
					ASSERT_NE(transferGuests[i]->archiveChunk, nullptr)
						<< "Real VCMI host did not return guest " << i << "'s second mod";
					const auto & chunk = *transferGuests[i]->archiveChunk;
					ASSERT_TRUE(chunk.granted);
					EXPECT_EQ(chunk.rootId, secondMod);
					EXPECT_EQ(chunk.sha256, nextArchive.sha256);
					ASSERT_EQ(chunk.offset, secondBytes[i]);
					if(i == 1 && secondBytes[i] == 0)
						EXPECT_EQ(chunk.data, interruptedChunk);
					ASSERT_EQ(chunk.totalBytes, nextArchive.bytes);
					ASSERT_FALSE(chunk.data.empty());
					ASSERT_LE(chunk.data.size(), 64U * 1024U);
					ASSERT_LE(chunk.data.size(), nextArchive.bytes - secondBytes[i]);
					secondOutputs[i].write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
					ASSERT_TRUE(secondOutputs[i].good());
					secondBytes[i] += chunk.data.size();
					transferGuests[i]->archiveChunk.reset();
				}
			}
			const ModListVerificationStatus bothMissing = {
				{requiredMod, ModVerificationStatus::NOT_INSTALLED},
				{secondMod, ModVerificationStatus::NOT_INSTALLED}
			};
			const ModArchiveHashes bothExpected = {
				{requiredMod, archive.sha256}, {secondMod, nextArchive.sha256}
			};
			for(std::size_t i = 0; i < transferGuests.size(); ++i)
			{
				secondOutputs[i].close();
				ASSERT_EQ(secondBytes[i], nextArchive.bytes);
				ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(
					guestDataPaths[i], secondMod, nextArchive.sha256, secondPaths[i]));
				ASSERT_TRUE(LanModPackageStage::stageVerifiedArchive(
					guestDataPaths[i], secondMod, nextArchive.sha256));
				const auto repeated = ModVerificationInfo::buildSyncPlanFromPersistentCache(
					bothMissing, bothExpected, guestDataPaths[i]);
				EXPECT_TRUE(repeated.reuseCachedArchive.contains(requiredMod));
				EXPECT_TRUE(repeated.reuseCachedArchive.contains(secondMod));
				EXPECT_TRUE(repeated.downloadOrUpdate.empty())
					<< "Rejoining must not download either previously verified root";
			}

			RecordProperty("interruptedMultiRootRetry", "passed");
			if(createdNativeVariant)
			{
				ASSERT_TRUE(previousNativeDigest);
				ASSERT_TRUE(previousNativeOffer);
				const auto & returningData = guestDataPaths.front();
				ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(returningData, secondMod, *previousNativeDigest));
				ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(returningData, secondMod, nextArchive.sha256));
				ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(returningData, *previousNativeOffer));
				const auto currentOffer = ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives);
				ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(returningData, currentOffer));
				auto currentStatuses = bothMissing;
				if(secondSubmod)
					currentStatuses.emplace(secondSubmod, ModVerificationStatus::NOT_INSTALLED);
				const auto currentPlan = LanModPackageStage::prepareCachedHostPlan(currentStatuses,
					syncedMods->archives, {}, returningData);
				ASSERT_TRUE(currentPlan);
				EXPECT_EQ(currentPlan->staged, bothExpected);
				EXPECT_TRUE(currentPlan->plan.downloadOrUpdate.empty());
				EXPECT_TRUE(currentPlan->plan.reuseCachedArchive.empty());
				EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(returningData, secondMod, *previousNativeDigest));
				EXPECT_FALSE(fs::exists(returningData / "Mods" / secondMod));
				RecordProperty("realNativeVariantTransferAndCacheReuse", "passed");
				RecordProperty("returningNativeGuestRenegotiatedOffer", "passed");
			}

			// CI uses disposable, explicitly generated mod shares. Refresh one ZIP
			// while the production host stays online and verify that a new preview
			// requires only that root; the other root remains a zero-byte cache hit.
			if(const char * allowRefresh = std::getenv("VCMI_LAN_TEST_SHARE_REFRESH"); allowRefresh && std::string(allowRefresh) == "1"
				&& std::string(requiredMod) == "lan-ci-fixture"
				&& std::string(secondMod) == "lan-ci-extra")
			{
				const char * configuredShareDirectory = std::getenv("VCMI_LAN_TEST_HOST_SHARE_DIR");
				const fs::path hostShareDirectory = configuredShareDirectory && *configuredShareDirectory
					? fs::path(configuredShareDirectory)
					: fs::path(VCMIDirs::get().userDataPath().native()) / "lan-mod-shares";
				const fs::path share = hostShareDirectory / (std::string(requiredMod) + ".zip");
				const fs::path originalCopy = isolated / "host-original.zip";
				const fs::path replacement = share.parent_path()
					/ (std::string(requiredMod) + "-lan-test-" + LanRelaunchToken::generate() + ".zip");
				ASSERT_TRUE(fs::copy_file(share, originalCopy));
				const auto restoreShare = vstd::makeScopeGuard([&]()
				{
					std::error_code error;
					fs::copy_file(originalCopy, replacement, fs::copy_options::overwrite_existing, error);
					if(!error)
						fs::rename(replacement, share, error);
					EXPECT_FALSE(error) << "Could not restore CI host's original mod ZIP: " << error.message();
					fs::remove(replacement, error);
				});
				// Withdrawing a share must appear in a fresh guest preview even
				// when the guest has already cached the previously offered bytes.
				fs::rename(share, replacement);
				PreviewGuest withdrawnPreview(true);
				network->getContext().restart();
				network->connectToRemote(withdrawnPreview, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(withdrawnPreview.error.empty()) << withdrawnPreview.error;
				const auto * withdrawnLobby = dynamic_cast<LobbyModSyncPreview *>(withdrawnPreview.response.get());
				ASSERT_NE(withdrawnLobby, nullptr);
				ASSERT_TRUE(withdrawnLobby->mods.contains(requiredMod));
				EXPECT_FALSE(withdrawnLobby->archives.contains(requiredMod));
				ASSERT_TRUE(withdrawnLobby->archives.contains(secondMod));
				const auto withdrawnAvailability = ModVerificationInfo::inspectHostArchiveAvailability(
					bothMissing, withdrawnLobby->archives, guestDataPaths.front());
				EXPECT_EQ(withdrawnAvailability.at(requiredMod), LanArchivePreviewState::UNAVAILABLE);
				EXPECT_EQ(withdrawnAvailability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				EXPECT_FALSE(ModVerificationInfo::canPrepareMissingHostArchives(bothMissing, withdrawnAvailability, {}));
				EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(guestDataPaths.front(), requiredMod, archive.sha256));
				withdrawnPreview.connection->close();

				// Republishing the identical package needs only a fresh preview;
				// neither cached archive should require another download.
				fs::rename(replacement, share);
				PreviewGuest republishedPreview(true);
				network->getContext().restart();
				network->connectToRemote(republishedPreview, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(republishedPreview.error.empty()) << republishedPreview.error;
				const auto * republishedLobby = dynamic_cast<LobbyModSyncPreview *>(republishedPreview.response.get());
				ASSERT_NE(republishedLobby, nullptr);
				EXPECT_EQ(ModVerificationInfo::fingerprintLanHostOffer(republishedLobby->mods, republishedLobby->archives),
					approvedJoinFingerprint);
				const auto republishedAvailability = ModVerificationInfo::inspectHostArchiveAvailability(
					bothMissing, republishedLobby->archives, guestDataPaths.front());
				EXPECT_EQ(republishedAvailability.at(requiredMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				EXPECT_EQ(republishedAvailability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				EXPECT_TRUE(ModVerificationInfo::canPrepareMissingHostArchives(bothMissing, republishedAvailability, {}));
				EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(republishedAvailability, republishedLobby->archives), 0U);

				// Exercise the real cached-join preparation with the received
				// manifest, including the host's active child when configured.
				auto cachedStatuses = bothMissing;
				if(secondSubmod)
				{
					ASSERT_TRUE(republishedLobby->mods.contains(secondSubmod));
					cachedStatuses.emplace(secondSubmod, ModVerificationStatus::NOT_INSTALLED);
				}
				const auto prepared = LanModPackageStage::prepareCachedHostPlan(
					cachedStatuses, republishedLobby->archives, {}, guestDataPaths.front());
				ASSERT_TRUE(prepared);
				EXPECT_EQ(prepared->staged, bothExpected);
				EXPECT_TRUE(prepared->plan.activate.contains(requiredMod));
				EXPECT_TRUE(prepared->plan.activate.contains(secondMod));
				EXPECT_TRUE(prepared->plan.downloadOrUpdate.empty());
				if(secondSubmod)
				{
					EXPECT_TRUE(prepared->plan.activate.contains(secondSubmod));
					// A guest with the private root but without its required
					// child cannot use the cached host ZIP to fill the gap.
					auto privateStatuses = cachedStatuses;
					privateStatuses.at(secondMod) = ModVerificationStatus::FULL_MATCH;
					const std::vector<TModID> privateInstalled{secondMod};
					const auto privateAvailability = ModVerificationInfo::inspectHostArchiveAvailability(
						privateStatuses, republishedLobby->archives, guestDataPaths.front());
					ASSERT_EQ(privateAvailability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
					EXPECT_FALSE(ModVerificationInfo::canPrepareMissingHostArchives(
						privateStatuses, privateAvailability, privateInstalled));
					EXPECT_EQ(ModVerificationInfo::getLanPreviewAction(
						privateStatuses.at(secondSubmod), privateAvailability.at(secondMod), false, false,
						ModVerificationInfo::hasPrivateLanModConflict(secondSubmod, privateStatuses.at(secondSubmod), privateInstalled)),
						LanModPreviewAction::PRIVATE_CONFLICT);
					EXPECT_FALSE(LanModPackageStage::prepareCachedHostPlan(
						privateStatuses, republishedLobby->archives, privateInstalled, guestDataPaths.front()));
					EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(
						guestDataPaths.front(), secondMod, nextArchive.sha256));
					RecordProperty("liveCachedPrivateSubmodConflict", "passed");
				}
				republishedPreview.connection->close();
				RecordProperty("withdrawnAndRepublishedHostShare", "passed");

				ASSERT_TRUE(fs::copy_file(share, replacement));
				zipFile zip = zipOpen(replacement.string().c_str(), APPEND_STATUS_ADDINZIP);
				ASSERT_NE(zip, nullptr);
				const std::string markerName = std::string(requiredMod) + "/assets/lan-refresh-fixture.txt";
				const std::string markerBytes = "VCMI LAN host archive changed without changing mod version";
				ASSERT_EQ(zipOpenNewFileInZip(zip, markerName.c_str(), nullptr,
					nullptr, 0, nullptr, 0, nullptr, 0, 0), ZIP_OK);
				EXPECT_EQ(zipWriteInFileInZip(zip, markerBytes.data(),
					static_cast<unsigned int>(markerBytes.size())), ZIP_OK);
				EXPECT_EQ(zipCloseFileInZip(zip), ZIP_OK);
				ASSERT_EQ(zipClose(zip, nullptr), ZIP_OK);
				fs::rename(replacement, share); // Linux atomic publication of the updated ZIP.

				PreviewGuest updatedPreview(true);
				network->getContext().restart();
				network->connectToRemote(updatedPreview, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(updatedPreview.error.empty()) << updatedPreview.error;
				const auto * updatedLobby = dynamic_cast<LobbyModSyncPreview *>(updatedPreview.response.get());
				ASSERT_NE(updatedLobby, nullptr);
				ASSERT_TRUE(updatedLobby->archives.contains(requiredMod));
				ASSERT_TRUE(updatedLobby->archives.contains(secondMod));
				const auto & changed = updatedLobby->archives.at(requiredMod);
				EXPECT_EQ(updatedLobby->mods.at(requiredMod).version, syncedMods->mods.at(requiredMod).version);
				EXPECT_NE(changed.sha256, archive.sha256);
				EXPECT_EQ(updatedLobby->archives.at(secondMod).sha256, nextArchive.sha256);

				// A previously approved preview cannot register a player after
				// the live host's offer changes, even with the same mod version.
				ASSERT_TRUE(updatedLobby->acceptingPlayers);
				ASSERT_NE(approvedJoinFingerprint,
					ModVerificationInfo::fingerprintLanHostOffer(updatedLobby->mods, updatedLobby->archives));
				JoinGuest staleGuest;
				staleGuest.playerName = "LAN stale registration guest";
				staleGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
					+ approvedJoinFingerprint + ":00000000-0000-4000-8000-000000000019";
				network->getContext().restart();
				network->connectToRemote(staleGuest, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(staleGuest.disconnected);
				ASSERT_FALSE(staleGuest.joined);
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), staleGuest.playerName), 0);
				RecordProperty("staleLanOfferRegistration", "passed");

				// Consent for the old complete offer cannot authorize even an unchanged root.
				JoinGuest staleArchive;
				staleArchive.archiveOnly = true;
				staleArchive.uuid = "offer:" + approvedJoinFingerprint + ":00000000-0000-4000-8000-000000000021";
				network->getContext().restart();
				network->connectToRemote(staleArchive, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(staleArchive.disconnected);
				ASSERT_FALSE(staleArchive.joined);
				ASSERT_EQ(staleArchive.archiveChunk, nullptr);

				JoinGuest refreshedArchive;
				refreshedArchive.archiveOnly = true;
				refreshedArchive.uuid = "offer:" + ModVerificationInfo::fingerprintLanHostOffer(updatedLobby->mods, updatedLobby->archives)
					+ ":00000000-0000-4000-8000-000000000022";
				network->getContext().restart();
				network->connectToRemote(refreshedArchive, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(refreshedArchive.joined) << refreshedArchive.error;
				EXPECT_EQ(refreshedArchive.assignedHostId, originalHostId);
				const auto changedAvailability = ModVerificationInfo::inspectHostArchiveAvailability(
					bothMissing, updatedLobby->archives, guestDataPaths.front());
				ASSERT_EQ(changedAvailability.at(requiredMod), LanArchivePreviewState::OFFERED_BY_HOST);
				ASSERT_EQ(changedAvailability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(
					changedAvailability, updatedLobby->archives), changed.bytes);
				const ModArchiveHashes changedHashes = {
					{requiredMod, changed.sha256}, {secondMod, nextArchive.sha256}
				};
				const auto changedPlan = ModVerificationInfo::buildSyncPlanFromPersistentCache(
					bothMissing, changedHashes, guestDataPaths.front());
				EXPECT_TRUE(changedPlan.downloadOrUpdate.contains(requiredMod));
				EXPECT_FALSE(changedPlan.downloadOrUpdate.contains(secondMod));
				EXPECT_TRUE(changedPlan.reuseCachedArchive.contains(secondMod));

				const fs::path changedPath = isolated / "updated-root.zip";
				std::ofstream changedOutput(changedPath, std::ios::binary);
				ASSERT_TRUE(changedOutput.good());
				std::uint64_t changedReceived = 0;
				while(changedReceived < changed.bytes)
				{
					LobbyQueryLanModArchiveChunk request;
					request.rootId = requiredMod;
					request.sha256 = changed.sha256;
					request.offset = static_cast<std::int64_t>(changedReceived);
					refreshedArchive.peer->sendPack(request);
					network->getContext().restart();
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_NE(refreshedArchive.archiveChunk, nullptr);
					const auto & chunk = *refreshedArchive.archiveChunk;
					ASSERT_TRUE(chunk.granted);
					ASSERT_EQ(chunk.sha256, changed.sha256);
					ASSERT_EQ(chunk.rootId, requiredMod);
					ASSERT_EQ(chunk.offset, changedReceived);
					ASSERT_EQ(chunk.totalBytes, changed.bytes);
					ASSERT_FALSE(chunk.data.empty());
					ASSERT_LE(chunk.data.size(), changed.bytes - changedReceived);
					changedOutput.write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
					ASSERT_TRUE(changedOutput.good());
					changedReceived += chunk.data.size();
					refreshedArchive.archiveChunk.reset();
				}
				changedOutput.close();
				ASSERT_EQ(changedReceived, changed.bytes);
				refreshedArchive.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));
				RecordProperty("negotiatedArchiveOfferRegistration", "passed");
				ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(
					guestDataPaths.front(), requiredMod, changed.sha256, changedPath));
				const auto cachedAgain = ModVerificationInfo::buildSyncPlanFromPersistentCache(
					bothMissing, changedHashes, guestDataPaths.front());
				EXPECT_TRUE(cachedAgain.downloadOrUpdate.empty());
				EXPECT_TRUE(cachedAgain.reuseCachedArchive.contains(requiredMod));
				EXPECT_TRUE(cachedAgain.reuseCachedArchive.contains(secondMod));
				// Both content-addressed versions remain available for later sessions.
				const auto originalPlan = ModVerificationInfo::buildSyncPlanFromPersistentCache(
					bothMissing, bothExpected, guestDataPaths.front());
				EXPECT_TRUE(originalPlan.downloadOrUpdate.empty());

				// Retry the rejected player after a fresh preview and selective cache refresh.
				PreviewGuest refreshedPreview(true);
				network->getContext().restart();
				network->connectToRemote(refreshedPreview, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(refreshedPreview.error.empty()) << refreshedPreview.error;
				const auto * refreshedLobby = dynamic_cast<LobbyModSyncPreview *>(refreshedPreview.response.get());
				ASSERT_NE(refreshedLobby, nullptr);
				ASSERT_TRUE(refreshedLobby->acceptingPlayers);
				ASSERT_EQ(refreshedLobby->participantNames, updatedLobby->participantNames);
				const auto refreshedFingerprint = ModVerificationInfo::fingerprintLanHostOffer(refreshedLobby->mods, refreshedLobby->archives);
				ASSERT_EQ(refreshedFingerprint, ModVerificationInfo::fingerprintLanHostOffer(updatedLobby->mods, updatedLobby->archives));
				refreshedPreview.connection->close();

				JoinGuest refreshedGuest;
				refreshedGuest.playerName = staleGuest.playerName;
				refreshedGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
					+ refreshedFingerprint + ":00000000-0000-4000-8000-000000000019";
				network->getContext().restart();
				network->connectToRemote(refreshedGuest, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(refreshedGuest.joined) << refreshedGuest.error;
				EXPECT_EQ(refreshedGuest.assignedHostId, originalHostId);
				EXPECT_NE(refreshedGuest.assignedClientId, guest.assignedClientId);
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), refreshedGuest.playerName), 1);
				refreshedGuest.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));

				PreviewGuest afterRefreshDeparture(true);
				network->getContext().restart();
				network->connectToRemote(afterRefreshDeparture, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(afterRefreshDeparture.error.empty()) << afterRefreshDeparture.error;
				const auto * afterDepartureLobby = dynamic_cast<LobbyModSyncPreview *>(afterRefreshDeparture.response.get());
				ASSERT_NE(afterDepartureLobby, nullptr);
				ASSERT_TRUE(afterDepartureLobby->acceptingPlayers);
				ASSERT_EQ(afterDepartureLobby->participantNames, updatedLobby->participantNames);
				afterRefreshDeparture.connection->close();
				RecordProperty("refreshedLanOfferRejoin", "passed");
				updatedPreview.connection->close();
				// NetworkConnection reports cancelled reads through its listener.
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				ASSERT_TRUE(updatedPreview.disconnected);
			}
		}
		// Remove both archive-only connections while keeping the real player.
		transferGuests[0]->connection->close();
		transferGuests[1]->connection->close();
		network->getContext().restart();
		network->getContext().run_for(std::chrono::seconds(2));
#if defined(_WIN32) && !defined(VCMI_MOBILE)
		if(stagedConfig)
		{
			// Mount the archive in the exact profile that received the live TCP chunks.
			ASSERT_NO_FATAL_FAILURE(verifyDesktopClientRecoveryAfterCrash(true, archive.sha256, false, nullptr, {}, syncedMods->archives));
			const auto afterRecovery = ModVerificationInfo::buildSyncPlanFromPersistentCache(
				missing, expected, guestDataPaths.front());
			EXPECT_TRUE(afterRecovery.downloadOrUpdate.empty());
			EXPECT_TRUE(afterRecovery.reuseCachedArchive.contains(requiredMod));
			RecordProperty("windowsTcpMountRecovery", "passed");

			// Measure real host payload across the recovered Windows profile's next preview and mount.
			std::optional<std::uint64_t> repeatPayload;
			if(hostLog)
			{
				ASSERT_TRUE(fs::is_regular_file(hostLog));
				repeatPayload = hostPayloadBytes();
				ASSERT_GT(*repeatPayload, 0U);
			}
			// A new lobby preview must reuse the recovered guest's existing archive.
			PreviewGuest repeatPreview(true);
			network->getContext().restart();
			network->connectToRemote(repeatPreview, hostAddress, static_cast<std::uint16_t>(port));
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(repeatPreview.error.empty()) << repeatPreview.error;
			const auto * repeatLobby = dynamic_cast<LobbyModSyncPreview *>(repeatPreview.response.get());
			ASSERT_NE(repeatLobby, nullptr);
			ASSERT_TRUE(repeatLobby->acceptingPlayers);
			ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(repeatLobby->mods, repeatLobby->archives),
				ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives));
			const auto availability = ModVerificationInfo::inspectHostArchiveAvailability(
				missing, repeatLobby->archives, guestDataPaths.front());
			ASSERT_EQ(availability.at(requiredMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
			ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availability, repeatLobby->archives), 0U);
			const auto repeatedPlan = ModVerificationInfo::buildSyncPlanFromPersistentCache(
				missing, {{requiredMod, repeatLobby->archives.at(requiredMod).sha256}}, guestDataPaths.front());
			ASSERT_TRUE(repeatedPlan.downloadOrUpdate.empty());
			ASSERT_TRUE(repeatedPlan.reuseCachedArchive.contains(requiredMod));
			repeatPreview.connection->close();

			// Register with the real host using the endpoint and approved offer
			// read back from the Windows client's controlled startup settings.
			const LanRejoinTarget repeatTarget{hostAddress, static_cast<std::uint16_t>(port), true,
				{"LAN recovered Windows cache guest"}, false, approvedJoinFingerprint};
			ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(
				guestDataPaths.front(), repeatTarget.approvedHostModsSha256));
			bool registered = false;
			const auto verifyRepeatJoin = [&](const LanRejoinTarget & target)
			{
				ASSERT_TRUE(target.previewCapability);
				ASSERT_EQ(target.playerNames.size(), 1U);
				ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(
					guestDataPaths.front(), target.approvedHostModsSha256));
				PreviewGuest preview(target.previewCapability);
				network->getContext().restart();
				network->connectToRemote(preview, target.hostname, target.port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(preview.error.empty()) << preview.error;
				const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
				ASSERT_NE(room, nullptr);
				ASSERT_TRUE(room->acceptingPlayers);
				ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(room->mods, room->archives),
					target.approvedHostModsSha256);
				const auto local = ModVerificationInfo::inspectHostArchiveAvailability(
					missing, room->archives, guestDataPaths.front());
				ASSERT_EQ(local.at(requiredMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(local, room->archives), 0U);
				preview.connection->close();

				JoinGuest cachedGuest;
				cachedGuest.playerName = target.playerNames.front();
				cachedGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
					+ target.approvedHostModsSha256 + ":00000000-0000-4000-8000-000000000025";
				network->getContext().restart();
				network->connectToRemote(cachedGuest, target.hostname, target.port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(cachedGuest.joined) << cachedGuest.error;
				ASSERT_EQ(cachedGuest.assignedHostId, originalHostId);
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(),
					cachedGuest.playerName), 1);
				cachedGuest.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));
				ASSERT_TRUE(cachedGuest.disconnected);
				registered = true;
			};
			ASSERT_NO_FATAL_FAILURE(verifyDesktopClientRecoveryAfterCrash(
				true, repeatLobby->archives.at(requiredMod).sha256, true, &repeatTarget, verifyRepeatJoin, repeatLobby->archives));
			ASSERT_TRUE(registered);
			RecordProperty("windowsRepeatCacheMountRecovery", "passed");
			network->getContext().restart();
			network->getContext().run_for(std::chrono::milliseconds(250));
			if(repeatPayload)
			{
				ASSERT_EQ(hostPayloadBytes(), *repeatPayload) << "Windows repeat cache mount or registration retransmitted archive bytes";
				if(!HasFailure())
				{
					RecordProperty("windowsRepeatCacheMountZeroPayload", "passed");
					RecordProperty("windowsRepeatCacheRegisteredZeroPayload", "passed");
					RecordProperty("windowsMixedInstalledCachedRecoveryZeroPayload", "passed");
				}
			}
		}
#elif defined(__linux__) && !defined(VCMI_MOBILE)
		if(std::string(requiredMod) == "lan-ci-fixture" && secondMod
			&& std::string(secondMod) == "lan-ci-extra" && !std::getenv("VCMI_LAN_TEST_GUI_CLIENT"))
		{
			// Start the linked desktop client using the very cache populated by
			// the first live TCP downloader, with no installed copy of this root.
			// Keep the listener alive through both client startups and queued TCP callbacks.
			const auto & secondArchive = syncedMods->archives.at(secondMod);
			const ModArchiveHashes bothExpected = {{requiredMod, archive.sha256}, {secondMod, secondArchive.sha256}};
			const ModListVerificationStatus bothMissing = {
				{requiredMod, ModVerificationStatus::NOT_INSTALLED},
				{secondMod, ModVerificationStatus::NOT_INSTALLED}
			};
			const auto & retryGuestData = guestDataPaths[1];
			// The driver consented to this exact offer before downloading both roots.
			ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(retryGuestData, approvedJoinFingerprint));
			std::optional<std::uint64_t> cachedJoinPayload;
			if(hostLog)
			{
				ASSERT_TRUE(fs::is_regular_file(hostLog));
				cachedJoinPayload = hostPayloadBytes();
				ASSERT_GT(*cachedJoinPayload, 0U);
			}
			unsigned int stagedJoins = 0;
			const LanRejoinTarget cacheTarget{hostAddress, static_cast<std::uint16_t>(port), true,
				{cacheMatchRequested && !mixedMatchRequested ? "LAN concurrent guest" : "LAN recovered cache guest"}, false, approvedJoinFingerprint};
			const auto verifyStagedJoin = [&](const LanRejoinTarget & target)
			{
				ASSERT_TRUE(target.previewCapability);
				ASSERT_EQ(target.playerNames.size(), 1U);
				PreviewGuest repeatPreview(target.previewCapability);
				network->getContext().restart();
				network->connectToRemote(repeatPreview, target.hostname, target.port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(repeatPreview.error.empty()) << repeatPreview.error;
				const auto * repeatLobby = dynamic_cast<LobbyModSyncPreview *>(repeatPreview.response.get());
				ASSERT_NE(repeatLobby, nullptr);
				ASSERT_TRUE(repeatLobby->acceptingPlayers);
				ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(repeatLobby->mods, repeatLobby->archives),
					ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives));
				const auto availability = ModVerificationInfo::inspectHostArchiveAvailability(
					bothMissing, repeatLobby->archives, retryGuestData);
				ASSERT_EQ(availability.at(requiredMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				ASSERT_EQ(availability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
				ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availability, repeatLobby->archives), 0U);
				const auto repeatedPlan = ModVerificationInfo::buildSyncPlanFromPersistentCache(
					bothMissing, bothExpected, retryGuestData);
				ASSERT_TRUE(repeatedPlan.downloadOrUpdate.empty());
				ASSERT_TRUE(repeatedPlan.reuseCachedArchive.contains(requiredMod));
				ASSERT_TRUE(repeatedPlan.reuseCachedArchive.contains(secondMod));
				repeatPreview.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				ASSERT_TRUE(repeatPreview.disconnected);

				// Register using the selected endpoint, identity and offer read
				// from the actual controlled client startup's temporary settings.
				const auto fingerprint = ModVerificationInfo::fingerprintLanHostOffer(repeatLobby->mods, repeatLobby->archives);
				ASSERT_EQ(fingerprint, target.approvedHostModsSha256);
				ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(retryGuestData, target.approvedHostModsSha256));
				JoinGuest cachedGuest;
				cachedGuest.playerName = target.playerNames.front();
				cachedGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
					+ target.approvedHostModsSha256 + ":00000000-0000-4000-8000-000000000023";
				network->getContext().restart();
				network->connectToRemote(cachedGuest, target.hostname, target.port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(cachedGuest.joined) << cachedGuest.error;
				ASSERT_EQ(cachedGuest.assignedHostId, originalHostId);
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), cachedGuest.playerName),
					++stagedJoins);
				cachedGuest.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));
				ASSERT_TRUE(cachedGuest.disconnected);
				if(cachedJoinPayload)
					ASSERT_EQ(hostPayloadBytes(), *cachedJoinPayload) << "Recovered cache join transmitted archive bytes";
				if(cacheMatchRequested && !mixedMatchRequested)
					recoveredCacheMatchTarget = target;
			};
			ASSERT_NO_FATAL_FAILURE(verifyDesktopClientMountAndRecovery(
				requiredMod, retryGuestData, archive.sha256, verifyStagedJoin, {{secondMod, secondArchive.sha256}}, cacheTarget));
			// Both registrations used the persisted target before restoring the
			// guest profile, including the second round after crash recovery.
			ASSERT_EQ(stagedJoins, 2U);
			if(cacheMatchRequested && !mixedMatchRequested)
				recoveredCacheMatchData = retryGuestData;
			if(cachedJoinPayload && !HasFailure())
				RecordProperty("linuxRecoveredCacheJoinZeroPayload", "passed");
			RecordProperty("linuxRepeatCacheMountRecovery", "passed");
			const auto afterRecovery = ModVerificationInfo::buildSyncPlanFromPersistentCache(
				bothMissing, bothExpected, retryGuestData);
			EXPECT_TRUE(afterRecovery.downloadOrUpdate.empty());
			EXPECT_TRUE(afterRecovery.reuseCachedArchive.contains(requiredMod));
			EXPECT_TRUE(afterRecovery.reuseCachedArchive.contains(secondMod));
			if(!HasFailure())
				RecordProperty("linuxInterruptedMultiRootMountRecovery", "passed");
			network->getContext().restart();
			network->getContext().run_for(std::chrono::milliseconds(250));

			if(!cacheMatchRequested || mixedMatchRequested)
			{
				// A separate guest has the first root installed and only the
				// second root cached from the actual host's earlier TCP transfer.
				const auto mixedData = isolated / "guest-mixed" / "vcmi";
				ASSERT_TRUE(fs::create_directories(mixedData));
				const auto cachedSecond = LanModArchiveCache::findVerifiedArchive(
					retryGuestData, secondMod, secondArchive.sha256);
				ASSERT_TRUE(cachedSecond);
				ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(
					mixedData, secondMod, secondArchive.sha256, *cachedSecond));
				ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(mixedData, requiredMod, archive.sha256));
				ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(mixedData, approvedJoinFingerprint));

				const ModListVerificationStatus mixedStatuses{
					{requiredMod, ModVerificationStatus::DISABLED},
					{secondMod, ModVerificationStatus::NOT_INSTALLED},
					{"lan-ci-extra.units", ModVerificationStatus::NOT_INSTALLED}
				};
				const LanRejoinTarget mixedTarget{hostAddress, static_cast<std::uint16_t>(port), true,
					{mixedMatchRequested ? "LAN concurrent guest" : "LAN mixed installed and cached guest"}, false, approvedJoinFingerprint};
				unsigned int mixedJoins = 0;
				const auto verifyMixedJoin = [&](const LanRejoinTarget & target)
				{
					PreviewGuest preview(target.previewCapability);
					network->getContext().restart();
					network->connectToRemote(preview, target.hostname, target.port);
					network->getContext().run_for(std::chrono::seconds(4));
					ASSERT_TRUE(preview.error.empty()) << preview.error;
					const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
					ASSERT_NE(room, nullptr);
					ASSERT_TRUE(room->acceptingPlayers);
					ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(room->mods, room->archives),
						target.approvedHostModsSha256);
					const auto availability = ModVerificationInfo::inspectHostArchiveAvailability(
						mixedStatuses, room->archives, mixedData);
					ASSERT_FALSE(availability.contains(requiredMod));
					ASSERT_EQ(availability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
					ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availability, room->archives), 0U);
					ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(mixedData, target.approvedHostModsSha256));
					preview.connection->close();

					JoinGuest mixedGuest;
					mixedGuest.playerName = target.playerNames.front();
					mixedGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
						+ target.approvedHostModsSha256 + ":00000000-0000-4000-8000-000000000024";
					network->getContext().restart();
					network->connectToRemote(mixedGuest, target.hostname, target.port);
					network->getContext().run_for(std::chrono::seconds(4));
					ASSERT_TRUE(mixedGuest.joined) << mixedGuest.error;
					ASSERT_EQ(mixedGuest.assignedHostId, originalHostId);
					ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), mixedGuest.playerName),
						++mixedJoins);
					mixedGuest.connection->close();
					network->getContext().restart();
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_TRUE(mixedGuest.disconnected);
					if(cachedJoinPayload)
						ASSERT_EQ(hostPayloadBytes(), *cachedJoinPayload);
					if(mixedMatchRequested)
						recoveredCacheMatchTarget = target;
				};
				ASSERT_NO_FATAL_FAILURE(verifyDesktopClientMountAndRecovery(
					secondMod, mixedData, secondArchive.sha256, verifyMixedJoin, {}, mixedTarget,
					mixedMatchRequested ? &recoverMixedMatch : nullptr,
					mixedMatchRequested ? &recoveredCacheMatchConfig : nullptr));
				if(mixedMatchRequested)
				{
					ASSERT_TRUE(recoverMixedMatch);
					ASSERT_FALSE(recoveredCacheMatchConfig.empty());
					recoveredCacheMatchData = mixedData;
				}
				ASSERT_EQ(mixedJoins, 2U);
				EXPECT_FALSE(LanModArchiveCache::findVerifiedArchive(mixedData, requiredMod, archive.sha256));
				EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(mixedData, secondMod, secondArchive.sha256));
				if(cachedJoinPayload && !HasFailure())
					RecordProperty("linuxMixedInstalledCachedJoinZeroPayload", "passed");
			}
		}
#endif
	}

	if(cacheMatchRequested)
	{
		ASSERT_TRUE(recoveredCacheMatchTarget.has_value()) << "Cache match requires the Linux downloaded multi-root fixture";
		ASSERT_FALSE(recoveredCacheMatchData.empty());
		ASSERT_NE(hostLog, nullptr) << "Cache match requires production archive telemetry";
	}

	PreviewGuest afterJoin(true);
	network->getContext().restart();
	network->connectToRemote(afterJoin, hostAddress, static_cast<std::uint16_t>(port));
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(afterJoin.error.empty()) << afterJoin.error;
	const auto * occupiedLobby = dynamic_cast<LobbyModSyncPreview *>(afterJoin.response.get());
	ASSERT_NE(occupiedLobby, nullptr);
	EXPECT_TRUE(occupiedLobby->acceptingPlayers);
	EXPECT_EQ(occupiedLobby->mods.size(), syncedMods->mods.size());
	ASSERT_EQ(occupiedLobby->participantNames.size(), 2);
	EXPECT_NE(std::find(occupiedLobby->participantNames.begin(), occupiedLobby->participantNames.end(),
		"LAN integration host"), occupiedLobby->participantNames.end());
	EXPECT_NE(std::find(occupiedLobby->participantNames.begin(), occupiedLobby->participantNames.end(),
		"LAN integration guest"), occupiedLobby->participantNames.end());

	// Exercise the real-host reconnection path alongside VCMI's durable installed-only
	// mod preset. The independent server remains alive while the guest disconnects,
	// stages a previously disabled local mod, and loads its saved rejoin endpoint.
	guest.connection->close();
	ModsPresetState beforeRelaunch(true);
	const std::string guestOnlyMod = "roe-demo";
	const auto initialGuestMods = beforeRelaunch.getActiveMods();
	const bool guestOnlyInitiallyActive =
		std::find(initialGuestMods.begin(), initialGuestMods.end(), guestOnlyMod) != initialGuestMods.end();
	if(requiredMod)
	{
		// A real guest may have a private gameplay mod that the host does not use.
		// The LAN preset must disable it, then restore it after the guest leaves.
		ASSERT_EQ(syncedMods->mods.count(guestOnlyMod), 0);
		const auto & installed = LIBRARY->modh->getAllMods();
		ASSERT_NE(std::find(installed.begin(), installed.end(), guestOnlyMod), installed.end());
		beforeRelaunch.setModActive(guestOnlyMod, true);
		beforeRelaunch.saveConfigurationState();
	}
	const auto personalName = beforeRelaunch.getActivePreset();
	const auto personalPreset = beforeRelaunch.exportCurrentPreset().toCompactString();
	const auto personalPresets = beforeRelaunch.getAllPresets();
	const auto personalMods = beforeRelaunch.getActiveMods();
	const std::string stagedModId = requiredMod ? requiredMod : "roe-demo";
	ASSERT_EQ(std::find(personalMods.begin(), personalMods.end(), stagedModId), personalMods.end())
		<< "Integration fixture needs the host-required mod initially disabled";
	const auto restoreGuestSettings = vstd::makeScopeGuard([requiredMod, guestOnlyMod, guestOnlyInitiallyActive]()
	{
		try
		{
			ModsPresetState recovery(true);
			recovery.restoreLanSession();
			if(requiredMod)
			{
				// Undo only the test's personal-mod modification after checking that
				// the LAN recovery restored it exactly.
				recovery.setModActive(guestOnlyMod, guestOnlyInitiallyActive);
				recovery.saveConfigurationState();
			}
		}
		catch(const std::exception & e)
		{
			ADD_FAILURE() << "Could not restore actual guest mod settings after LAN test: " << e.what();
		}
	});

	ModSyncPlan localOnly;
	if(requiredMod)
	{
		// Build the complete plan for the live host, rather than testing just
		// one required mod. The guest-only mod is active in the personal preset.
		auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(syncedMods->mods);
		const auto found = statuses.find(stagedModId);
		ASSERT_NE(found, statuses.end());
		// Test mode always injects vcmi-test into the resolved mod list, even
		// when a temporary LAN preset disables it. It is not a player mod.
		statuses.erase("vcmi-test");
		statuses[guestOnlyMod] = ModVerificationStatus::EXCESSIVE;
		const auto planFromHost = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
		ASSERT_TRUE(planFromHost.has_value());
		localOnly = *planFromHost;
		EXPECT_EQ(localOnly.deactivate.count(guestOnlyMod), 1);
	}
	else
		localOnly.activate.insert(stagedModId);
	ASSERT_TRUE(localOnly.downloadOrUpdate.empty());
	ASSERT_EQ(localOnly.activate.count(stagedModId), 1);
	if(requiredMod)
	{
		// The real lobby now preflights its installed-only plan before offering Join.
		EXPECT_TRUE(LIBRARY->modh->canPrepareInstalledOnlyLanSession(localOnly, syncedMods->mods));
		auto impossibleHostMods = syncedMods->mods;
		ModVerificationInfo missingDependency;
		missingDependency.impactsGameplay = true;
		impossibleHostMods.emplace("lan-ci-uninstalled-dependency", missingDependency);
		EXPECT_FALSE(LIBRARY->modh->canPrepareInstalledOnlyLanSession(localOnly, impossibleHostMods));
		ModsPresetState afterPreflight(true);
		EXPECT_EQ(afterPreflight.getActivePreset(), personalName);
		EXPECT_EQ(afterPreflight.exportCurrentPreset().toCompactString(), personalPreset);
		EXPECT_EQ(afterPreflight.getAllPresets(), personalPresets);
		EXPECT_EQ(afterPreflight.getActiveMods(), personalMods);
	}
	// Carry the actual UDP-selected endpoint through durable preparation and
	// the subsequent live TCP registration, just as the graphical guest does.
	const LanRejoinTarget savedHost{discoveredHost->address, discoveredHost->port,
		true, {"LAN integration guest"}, false,
		ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives)};
	std::optional<std::uint64_t> installedJoinPayload;
	if(hostLog)
	{
		ASSERT_TRUE(std::filesystem::is_regular_file(hostLog));
		installedJoinPayload = hostPayloadBytes();
		if(requiredMod)
			ASSERT_GT(*installedJoinPayload, 0U) << "Host telemetry must include the earlier live archive transfer";
	}
	// The map-enabled CI path returns after gameplay, so exercise a complete
	// installed-only join and rollback before the second join starts the match.
	const auto token = LanRelaunchToken::generate();
	{
		ModsPresetState firstPreparation(true);
		auto firstHost = savedHost;
		firstHost.approvedHostModsSha256 = ModVerificationInfo::fingerprintHostMods(syncedMods->mods);
		firstHost.installedOnlyApproval = true;
		firstPreparation.prepareInstalledOnlyLanSession(localOnly, firstHost);
		const auto firstToken = LanRelaunchToken::generate();
		firstPreparation.prepareControlledRelaunch(firstToken);

		// Change the actual server's archive offer while the installed-only guest is restarting.
		// The gameplay list stays unchanged; only the full archive-bound offer must change.
		std::filesystem::path withdrawnShare;
		std::filesystem::path parkedShare;
		bool shareWithdrawn = false;
		const auto restoreWithdrawnShare = vstd::makeScopeGuard([&]()
		{
			if(shareWithdrawn)
			{
				std::error_code error;
				std::filesystem::rename(parkedShare, withdrawnShare, error);
				EXPECT_FALSE(error) << "Could not restore the real host archive: " << error.message();
			}
		});
		const char * allowShareRefresh = std::getenv("VCMI_LAN_TEST_SHARE_REFRESH");
		const char * allowInstalledOnlyRefresh = std::getenv("VCMI_LAN_TEST_INSTALLED_ONLY_SHARE_REFRESH");
		const bool refreshDuringRelaunch = (allowShareRefresh && std::string(allowShareRefresh) == "1")
			|| (allowInstalledOnlyRefresh && std::string(allowInstalledOnlyRefresh) == "1");
		if(requiredMod && std::string(requiredMod) == "lan-ci-fixture"
			&& refreshDuringRelaunch && syncedMods->archives.contains(requiredMod))
		{
			const char * configuredShareDirectory = std::getenv("VCMI_LAN_TEST_HOST_SHARE_DIR");
			const auto shareDirectory = configuredShareDirectory && *configuredShareDirectory
				? std::filesystem::path(configuredShareDirectory)
				: std::filesystem::path(VCMIDirs::get().userDataPath().native()) / "lan-mod-shares";
			withdrawnShare = shareDirectory / (std::string(requiredMod) + ".zip");
			parkedShare = shareDirectory / (std::string(requiredMod) + "-relaunch-" + LanRelaunchToken::generate() + ".pending");
			ASSERT_TRUE(std::filesystem::is_regular_file(withdrawnShare));
			std::filesystem::rename(withdrawnShare, parkedShare);
			shareWithdrawn = true;
		}

		ModManager firstManager(JsonNode(), true, {}, firstToken);
		const auto firstTarget = firstManager.consumeLanRejoinTarget();
		ASSERT_TRUE(firstTarget.has_value());
		ASSERT_TRUE(firstTarget->installedOnlyApproval);
		EXPECT_EQ(firstTarget->approvedHostModsSha256, firstHost.approvedHostModsSha256);
		EXPECT_TRUE(localOnly.matchesResolvedHostMods(syncedMods->mods, firstManager.getActiveMods()));
		EXPECT_TRUE(localOnly.downloadOrUpdate.empty());
		EXPECT_TRUE(localOnly.reuseCachedArchive.empty());

		PreviewGuest firstPreview(true);
		network->getContext().restart();
		network->connectToRemote(firstPreview, firstTarget->hostname, firstTarget->port);
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(firstPreview.error.empty()) << firstPreview.error;
		const auto * firstLobby = dynamic_cast<LobbyModSyncPreview *>(firstPreview.response.get());
		ASSERT_NE(firstLobby, nullptr);
		ASSERT_TRUE(firstLobby->acceptingPlayers);
		ASSERT_TRUE(ModVerificationInfo::matchesLanRejoinApproval(firstLobby->mods, firstLobby->archives,
			firstTarget->approvedHostModsSha256, firstTarget->installedOnlyApproval));
		const auto firstLiveOffer = ModVerificationInfo::fingerprintLanHostOffer(firstLobby->mods, firstLobby->archives);
		if(shareWithdrawn)
		{
			EXPECT_FALSE(firstLobby->archives.contains(requiredMod));
			EXPECT_NE(firstLiveOffer, savedHost.approvedHostModsSha256);
			EXPECT_FALSE(ModVerificationInfo::matchesLanRejoinApproval(firstLobby->mods, firstLobby->archives,
				savedHost.approvedHostModsSha256, false));
		}
		firstPreview.connection->close();

		if(shareWithdrawn)
		{
			// A stale archive-bound registration must not occupy a seat. The
			// installed-only guest can still register with the fresh offer below.
			JoinGuest staleInstalledGuest;
			staleInstalledGuest.playerName = "LAN withdrawn offer guest";
			staleInstalledGuest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
				+ savedHost.approvedHostModsSha256 + ":00000000-0000-4000-8000-000000000029";
			network->getContext().restart();
			network->connectToRemote(staleInstalledGuest, firstTarget->hostname, firstTarget->port);
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(staleInstalledGuest.disconnected);
			ASSERT_FALSE(staleInstalledGuest.joined);
			EXPECT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(),
				staleInstalledGuest.playerName), 0);
			if(installedJoinPayload)
				EXPECT_EQ(hostPayloadBytes(), *installedJoinPayload);

			PreviewGuest afterStaleRegistration(true);
			network->getContext().restart();
			network->connectToRemote(afterStaleRegistration, firstTarget->hostname, firstTarget->port);
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(afterStaleRegistration.error.empty()) << afterStaleRegistration.error;
			const auto * reopened = dynamic_cast<LobbyModSyncPreview *>(afterStaleRegistration.response.get());
			ASSERT_NE(reopened, nullptr);
			EXPECT_TRUE(reopened->acceptingPlayers);
			EXPECT_EQ(reopened->participantNames, firstLobby->participantNames);
			EXPECT_EQ(ModVerificationInfo::fingerprintLanHostOffer(reopened->mods, reopened->archives), firstLiveOffer);
			afterStaleRegistration.connection->close();
			// NetworkConnection retains a listener reference until the cancelled read completes.
			network->getContext().restart();
			network->getContext().run_for(std::chrono::seconds(2));
			ASSERT_TRUE(afterStaleRegistration.disconnected);
		}

		JoinGuest firstPreparedConnection;
		firstPreparedConnection.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
			+ firstLiveOffer + ":" + firstPreparedConnection.uuid;
		network->getContext().restart();
		network->connectToRemote(firstPreparedConnection, firstTarget->hostname, firstTarget->port);
		network->getContext().run_for(std::chrono::seconds(4));
		ASSERT_TRUE(firstPreparedConnection.joined) << firstPreparedConnection.error;
		EXPECT_EQ(firstPreparedConnection.assignedHostId, originalHostId);
		firstPreparedConnection.connection->close();
		network->getContext().restart();
		network->getContext().run_for(std::chrono::seconds(2));

		firstManager.restoreLanSession();
		ModsPresetState firstRestored(true);
		EXPECT_EQ(firstRestored.getActivePreset(), personalName);
		EXPECT_EQ(firstRestored.exportCurrentPreset().toCompactString(), personalPreset);
		EXPECT_EQ(firstRestored.getAllPresets(), personalPresets);
		EXPECT_EQ(firstRestored.getActiveMods(), personalMods);
		if(installedJoinPayload)
			EXPECT_EQ(hostPayloadBytes(), *installedJoinPayload)
				<< "First installed-only negotiated join transmitted an archive";
		EXPECT_EQ(firstRestored.getActivePreset(), personalName);
		EXPECT_EQ(firstRestored.exportCurrentPreset().toCompactString(), personalPreset);
		EXPECT_EQ(firstRestored.getAllPresets(), personalPresets);
		EXPECT_EQ(firstRestored.getActiveMods(), personalMods);
		if(shareWithdrawn)
		{
			std::filesystem::rename(parkedShare, withdrawnShare);
			shareWithdrawn = false;
			RecordProperty("installedOnlyLiveOfferChangedDuringRelaunch", "passed");
		}

		if(requiredMod)
		{
			// The second join must go through the production ModManager gate,
			// not bypass it by writing a temporary preset directly.
			auto changedHostMods = syncedMods->mods;
			ModVerificationInfo missingDependency;
			missingDependency.impactsGameplay = true;
			changedHostMods.emplace("lan-ci-uninstalled-dependency", missingDependency);
			EXPECT_THROW(firstManager.prepareInstalledOnlyLanSession(localOnly, savedHost, changedHostMods),
				std::runtime_error);
			{
				ModsPresetState afterRejectedPreparation(true);
				EXPECT_EQ(afterRejectedPreparation.getActivePreset(), personalName);
				EXPECT_EQ(afterRejectedPreparation.exportCurrentPreset().toCompactString(), personalPreset);
				EXPECT_EQ(afterRejectedPreparation.getAllPresets(), personalPresets);
				EXPECT_EQ(afterRejectedPreparation.getActiveMods(), personalMods);
			}
			ASSERT_NO_THROW(firstManager.prepareInstalledOnlyLanSession(localOnly, savedHost, syncedMods->mods));
			firstManager.prepareControlledRelaunch(token);
		}
	}

	if(!requiredMod)
	{
		// The fallback fixture adds a local demo mod not advertised by the host;
		// retain its original preset-level coverage rather than claim host agreement.
		beforeRelaunch.prepareInstalledOnlyLanSession(localOnly, savedHost);
		beforeRelaunch.prepareControlledRelaunch(token);
	}
	// Recreate the production mod manager, including dependency resolution, from
	// the persisted LAN preset. Reading the JSON alone cannot prove the game loads it.
	ModManager relaunchedGuest(JsonNode(), true, {}, token);
	const auto resumedTarget = relaunchedGuest.consumeLanRejoinTarget();
	ASSERT_TRUE(resumedTarget.has_value());
	EXPECT_EQ(resumedTarget->hostname, savedHost.hostname);
	EXPECT_EQ(resumedTarget->port, savedHost.port);
	EXPECT_EQ(resumedTarget->playerNames, savedHost.playerNames);
	EXPECT_EQ(resumedTarget->approvedHostModsSha256, savedHost.approvedHostModsSha256);
	const auto & activeAfterRelaunch = relaunchedGuest.getActiveMods();
	EXPECT_NE(std::find(activeAfterRelaunch.begin(), activeAfterRelaunch.end(), stagedModId), activeAfterRelaunch.end());
	if(requiredMod)
		EXPECT_EQ(std::find(activeAfterRelaunch.begin(), activeAfterRelaunch.end(), guestOnlyMod), activeAfterRelaunch.end())
			<< "LAN guest must not load private gameplay mods absent from the host";
	EXPECT_TRUE(localOnly.matchesResolvedHostMods(syncedMods->mods, activeAfterRelaunch))
		<< "Reloaded client did not resolve the gameplay mods required by the live host";

	// Simulate the legacy query selected after a missed UDP reply during
	// relaunch. Renegotiating must recover the saved offer without registering.
	const auto registrationsBeforeRejoinPreview = host.observedGuestNames.size();
	PreviewGuest resumedLegacyPreview(false);
	network->getContext().restart();
	network->connectToRemote(resumedLegacyPreview, resumedTarget->hostname, resumedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(resumedLegacyPreview.error.empty()) << resumedLegacyPreview.error;
	ASSERT_NE(dynamic_cast<LobbyModsCheck *>(resumedLegacyPreview.response.get()), nullptr);
	ASSERT_EQ(dynamic_cast<LobbyModSyncPreview *>(resumedLegacyPreview.response.get()), nullptr);
	resumedLegacyPreview.connection->close();

	const bool resumedCapability = ServerDiscovery::probeHostPreview(resumedTarget->hostname, resumedTarget->port);
	ASSERT_TRUE(resumedCapability) << "Unable to renegotiate the saved LAN offer after a legacy query";
	PreviewGuest resumedPreview(resumedCapability);
	network->getContext().restart();
	network->connectToRemote(resumedPreview, resumedTarget->hostname, resumedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(resumedPreview.error.empty()) << resumedPreview.error;
	const auto * freshLobby = dynamic_cast<LobbyModSyncPreview *>(resumedPreview.response.get());
	ASSERT_NE(freshLobby, nullptr);
	EXPECT_TRUE(freshLobby->acceptingPlayers);
	EXPECT_EQ(freshLobby->mods.size(), syncedMods->mods.size());
	EXPECT_EQ(ModVerificationInfo::fingerprintLanHostOffer(freshLobby->mods, freshLobby->archives),
		resumedTarget->approvedHostModsSha256);
	EXPECT_EQ(host.observedGuestNames.size(), registrationsBeforeRejoinPreview)
		<< "Legacy preview and renegotiation must not reserve a playing seat";
	RecordProperty("resumedLegacyPreviewRenegotiatedManifest", "passed");
	if(requiredMod)
	{
		const auto requiredAfterRestart = freshLobby->mods.find(stagedModId);
		ASSERT_NE(requiredAfterRestart, freshLobby->mods.end());
		EXPECT_EQ(requiredAfterRestart->second.version, syncedMods->mods.at(stagedModId).version);
	}

	JoinGuest resumedConnection;
	resumedConnection.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
		+ resumedTarget->approvedHostModsSha256 + ":" + resumedConnection.uuid;
	network->getContext().restart();
	network->connectToRemote(resumedConnection, resumedTarget->hostname, resumedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(resumedConnection.joined) << "Relaunched guest could not rejoin live host: " << resumedConnection.error;
	EXPECT_EQ(resumedConnection.assignedHostId, originalHostId);
	EXPECT_EQ(host.peer->connectionID, originalHostId) << "Guest-rejoin notification changed the host's identity";
	EXPECT_NE(resumedConnection.assignedClientId, guest.assignedClientId);
	if(installedJoinPayload)
		EXPECT_EQ(hostPayloadBytes(), *installedJoinPayload)
			<< "Repeated installed-only negotiated join transmitted an archive";

	// Keep the concurrent player on the legacy registration path. The prepared
	// guest uses the negotiated offer fingerprint and both must reach gameplay.
	JoinGuest concurrentPlayer;
	JoinGuest rejoinedPlayer;
	concurrentPlayer.uuid = "00000000-0000-4000-8000-000000000006";
	concurrentPlayer.playerName = "LAN concurrent guest";
	network->getContext().restart();
	network->connectToRemote(concurrentPlayer, resumedTarget->hostname, resumedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(concurrentPlayer.joined) << "Second player could not join the independent VCMI server: " << concurrentPlayer.error;
	EXPECT_EQ(concurrentPlayer.assignedHostId, originalHostId);
	EXPECT_NE(concurrentPlayer.assignedClientId, resumedConnection.assignedClientId);

	PreviewGuest simultaneousPlayers(true);
	network->getContext().restart();
	network->connectToRemote(simultaneousPlayers, resumedTarget->hostname, resumedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(simultaneousPlayers.error.empty()) << simultaneousPlayers.error;
	const auto * twoGuestLobby = dynamic_cast<LobbyModSyncPreview *>(simultaneousPlayers.response.get());
	ASSERT_NE(twoGuestLobby, nullptr);
	EXPECT_TRUE(twoGuestLobby->acceptingPlayers);
	EXPECT_EQ(twoGuestLobby->humanPlayerSlots, 0U) << "Unknown map capacity must not appear as eight confirmed LAN slots";
	using JoinAvailability = LobbyModSyncPreview::JoinAvailability;
	EXPECT_EQ(twoGuestLobby->getJoinAvailability(4), JoinAvailability::OPEN);
	EXPECT_EQ(twoGuestLobby->participantNames.size(), 3);
	for(const auto & name : {"LAN integration host", "LAN integration guest", "LAN concurrent guest"})
		EXPECT_EQ(std::count(twoGuestLobby->participantNames.begin(), twoGuestLobby->participantNames.end(), name), 1)
			<< "Live LAN lobby lost or duplicated player " << name;
	simultaneousPlayers.connection->close();

	// Move beyond lobby registration: the production host's pre-start signal
	// must reach both real players before either leaves the LAN room.
	LobbyPrepareStartGame prepareStart;
	host.peer->sendPack(prepareStart);
	network->getContext().restart();
	const auto prepareDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
	while((!host.startPreparations || !resumedConnection.startPreparations
		|| !concurrentPlayer.startPreparations) && std::chrono::steady_clock::now() < prepareDeadline)
		network->getContext().run_one_for(std::chrono::milliseconds(50));
	EXPECT_TRUE(host.startPreparations) << "Real host did not receive its own lobby pre-start signal";
	EXPECT_TRUE(resumedConnection.startPreparations) << "Relaunched LAN guest missed the host's pre-start signal";
	EXPECT_TRUE(concurrentPlayer.startPreparations) << "Second LAN guest missed the host's pre-start signal";

	// Starting without a selected map must end the loading phase for every
	// registered player, without dropping the prepared guest or legacy peer.
	const auto hostMessagesBefore = host.lobbyMessages;
	const auto resumedMessagesBefore = resumedConnection.lobbyMessages;
	const auto concurrentMessagesBefore = concurrentPlayer.lobbyMessages;
	LobbyStartGame invalidStart;
	host.peer->sendPack(invalidStart);
	network->getContext().restart();
	const auto rejectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
	while((host.lobbyMessages == hostMessagesBefore
		|| resumedConnection.lobbyMessages == resumedMessagesBefore
		|| concurrentPlayer.lobbyMessages == concurrentMessagesBefore)
		&& std::chrono::steady_clock::now() < rejectDeadline)
		network->getContext().run_one_for(std::chrono::milliseconds(50));
	EXPECT_GT(host.lobbyMessages, hostMessagesBefore) << "Host must receive the start rejection";
	EXPECT_GT(resumedConnection.lobbyMessages, resumedMessagesBefore) << "Prepared guest must leave loading mode on a rejected start";
	EXPECT_GT(concurrentPlayer.lobbyMessages, concurrentMessagesBefore) << "Legacy guest must receive the same start rejection";
	EXPECT_FALSE(host.receivedInitializedStart);
	EXPECT_FALSE(resumedConnection.receivedInitializedStart);
	EXPECT_FALSE(concurrentPlayer.receivedInitializedStart);
	EXPECT_FALSE(resumedConnection.disconnected);
	EXPECT_FALSE(concurrentPlayer.disconnected);
	if(installedJoinPayload)
		EXPECT_EQ(hostPayloadBytes(), *installedJoinPayload) << "Rejected start must not transfer mod archives";
	RecordProperty("invalidStartNotifiedAllPlayers", "passed");

	// With an owner-supplied map, verify actual game-state delivery to both
	// headless clients after one guest prepared its disabled host mod.
	if(!std::getenv("VCMI_LAN_TEST_GUI_CLIENT"))
	{
		if(const char * mapResource = std::getenv("VCMI_LAN_TEST_START_MAP"); mapResource && *mapResource)
		{
			auto chosenMap = std::make_shared<CMapInfo>();
			ASSERT_NO_THROW(chosenMap->mapInit(mapResource));
			ASSERT_GE(chosenMap->amountOfHumanControllablePlayers, 3)
				<< "Select a map with three human-controllable player slots";
			if(cacheMatchRequested)
			{
				ASSERT_EQ(chosenMap->amountOfHumanControllablePlayers, 3U);
				ASSERT_TRUE(recoveredCacheMatchTarget.has_value());
			}
			LobbySetMap selectMap;
			selectMap.mapInfo = chosenMap;
			host.peer->sendPack(selectMap);
			network->getContext().restart();
			network->getContext().run_for(std::chrono::milliseconds(500));
			// Account separately for the intentional archive-only request below.
			std::uint64_t intentionalArchivePayload = 0;
			const auto fullRoomCache = isolated / "full-room-guest" / "vcmi";
			ModArchiveHashes fullRoomExpected;
			// NetworkConnection::close cancels the outstanding read asynchronously.
			// Keep each stack listener alive until its disconnect callback has run.
			const auto closeAndDrain = [&](auto & listener)
			{
				if(!listener.connection)
					return false;
				if(!listener.disconnected)
					listener.connection->close();
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				network->getContext().restart();
				while(!listener.disconnected && std::chrono::steady_clock::now() < deadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				return listener.disconnected;
			};

			// A populated three-human map is full with the host and two guests.
			// Opt-in preview must reject a fourth player; legacy wire replies stay intact.
			PreviewGuest legacyAtCapacity(false);
			PreviewGuest optInAtCapacity(true);
			network->getContext().restart();
			network->connectToRemote(legacyAtCapacity, hostAddress, static_cast<std::uint16_t>(port));
			network->connectToRemote(optInAtCapacity, hostAddress, static_cast<std::uint16_t>(port));
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(legacyAtCapacity.error.empty()) << legacyAtCapacity.error;
			ASSERT_TRUE(optInAtCapacity.error.empty()) << optInAtCapacity.error;
			ASSERT_NE(dynamic_cast<LobbyModsCheck *>(legacyAtCapacity.response.get()), nullptr);
			EXPECT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacyAtCapacity.response.get()), nullptr);
			const auto * occupied = dynamic_cast<LobbyModSyncPreview *>(optInAtCapacity.response.get());
			ASSERT_NE(occupied, nullptr);
			EXPECT_EQ(occupied->humanPlayerSlots,
				static_cast<std::uint32_t>(chosenMap->amountOfHumanControllablePlayers))
				<< "LAN preview must advertise the selected map capacity, not eight default slots";
			EXPECT_EQ(occupied->acceptingPlayers, chosenMap->amountOfHumanControllablePlayers > 3)
				<< "LAN preview must reflect human player slots in the selected map";
			ASSERT_TRUE(closeAndDrain(legacyAtCapacity)) << "legacyAtCapacity disconnect callback not delivered";
			ASSERT_TRUE(closeAndDrain(optInAtCapacity)) << "optInAtCapacity disconnect callback not delivered";
			const std::string rejectedLegacyUuid = "00000000-0000-4000-8000-000000000099";
			const std::string rejectedLegacyName = "LAN overflow guest";
			const std::string rejectedNegotiatedUuid = "00000000-0000-4000-8000-000000000209";
			const std::string rejectedNegotiatedName = "LAN negotiated overflow guest";
			const auto fullRoomFingerprint = ModVerificationInfo::fingerprintLanHostOffer(occupied->mods, occupied->archives);
			std::optional<std::uint64_t> beforeNegotiatedOverflow;
			if(chosenMap->amountOfHumanControllablePlayers == 3)
			{
				// The preview is not the admission gate: race an ordinary, legacy-
				// protocol fourth player against an already full selected map.
				// The production host must reject registration, not silently add
				// an unassigned player who can never take a turn.
				JoinGuest overflow;
				overflow.uuid = rejectedLegacyUuid;
				overflow.playerName = rejectedLegacyName;
				network->getContext().restart();
				network->connectToRemote(overflow, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_NE(overflow.connection, nullptr) << "Overflow guest never reached the host TCP registration";
				EXPECT_FALSE(overflow.joined) << "Full mapped lobby accepted a fourth player";
				EXPECT_FALSE(overflow.error.empty()) << "Rejected registration must close the established guest connection";

				// A guest with an approved, unchanged mod offer can still lose the
				// last seat before registration. The negotiated UUID must not bypass
				// admission or leave a phantom player behind.
				if(hostLog)
					beforeNegotiatedOverflow = hostPayloadBytes();
				const auto registrationsBeforeOverflow = host.observedGuestNames.size();
				JoinGuest negotiatedOverflow;
				negotiatedOverflow.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
					+ fullRoomFingerprint + ":" + rejectedNegotiatedUuid;
				negotiatedOverflow.playerName = rejectedNegotiatedName;
				network->getContext().restart();
				network->connectToRemote(negotiatedOverflow, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_NE(negotiatedOverflow.connection, nullptr);
				// A local cleanup must not masquerade as a host-side rejection.
				const bool rejectedByHost = negotiatedOverflow.disconnected;
				ASSERT_TRUE(closeAndDrain(negotiatedOverflow));
				ASSERT_TRUE(rejectedByHost) << "Full host did not close the negotiated registration";
				EXPECT_FALSE(negotiatedOverflow.joined);
				EXPECT_FALSE(negotiatedOverflow.error.empty());
				EXPECT_EQ(host.observedGuestNames.size(), registrationsBeforeOverflow);
				if(beforeNegotiatedOverflow)
					EXPECT_EQ(hostPayloadBytes(), *beforeNegotiatedOverflow);

				PreviewGuest afterRejectedJoin(true);
				network->getContext().restart();
				network->connectToRemote(afterRejectedJoin, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_TRUE(afterRejectedJoin.error.empty()) << afterRejectedJoin.error;
				const auto * stillFull = dynamic_cast<LobbyModSyncPreview *>(afterRejectedJoin.response.get());
				ASSERT_NE(stillFull, nullptr);
				EXPECT_FALSE(stillFull->acceptingPlayers);
				EXPECT_EQ(stillFull->participantNames.size(), 3U)
					<< "Rejected overflow join must not reserve a player slot";
				ASSERT_TRUE(closeAndDrain(afterRejectedJoin)) << "afterRejectedJoin disconnect callback not delivered";

				// A legacy guest must still be able to refresh the read-only preview after rejection.
				PreviewGuest legacyRetry(false);
				network->getContext().restart();
				network->connectToRemote(legacyRetry, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(legacyRetry.error.empty()) << legacyRetry.error;
				const auto * legacyRoom = dynamic_cast<LobbyModsCheck *>(legacyRetry.response.get());
				ASSERT_NE(legacyRoom, nullptr);
				EXPECT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacyRetry.response.get()), nullptr);
				EXPECT_EQ(legacyRoom->participantNames, stillFull->participantNames);
				EXPECT_EQ(legacyRoom->mods.size(), stillFull->mods.size());
				ASSERT_TRUE(closeAndDrain(legacyRetry)) << "legacyRetry disconnect callback not delivered";
				RecordProperty("legacyRegistrationRejectedThenPreview", "passed");

				// Full human capacity must not interfere with an archive-only
				// connection, even after an ordinary player join was rejected.
				if(requiredMod)
				{
					std::vector<std::string> roots{requiredMod};
					if(secondMod && std::string(secondMod) != requiredMod)
						roots.emplace_back(secondMod);
					const auto guestNotifications = resumedConnection.otherJoinNotifications;
					JoinGuest fullLobbyTransfer;
					JoinGuest retriedFullLobbyTransfer;
					JoinGuest * transfer = &fullLobbyTransfer;
					fullLobbyTransfer.archiveOnly = true;
					fullLobbyTransfer.uuid = std::string(LobbyClientConnected::lanArchiveOfferUuidPrefix)
						+ fullRoomFingerprint + ":" + rejectedNegotiatedUuid;
					network->getContext().restart();
					network->connectToRemote(fullLobbyTransfer, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(4));
					ASSERT_TRUE(fullLobbyTransfer.joined) << fullLobbyTransfer.error;
					EXPECT_EQ(fullLobbyTransfer.assignedHostId, originalHostId);

					ASSERT_FALSE(isolated.empty());
					const auto payloadBeforeFullRoomTransfer = hostLog ? hostPayloadBytes() : 0;
					ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(fullRoomCache, fullRoomFingerprint));
					for(const auto & root : roots)
					{
						const auto offer = stillFull->archives.find(root);
						ASSERT_NE(offer, stillFull->archives.end());
						ASSERT_GT(offer->second.bytes, 0);
						const auto receivedPath = isolated / ("full-room-" + root + ".zip");
						std::ofstream received(receivedPath, std::ios::binary);
						ASSERT_TRUE(received.good());
						std::uint64_t archiveOffset = 0;
						while(archiveOffset < static_cast<std::uint64_t>(offer->second.bytes))
						{
							LobbyQueryLanModArchiveChunk request;
							request.rootId = root;
							request.sha256 = offer->second.sha256;
							request.offset = static_cast<std::int64_t>(archiveOffset);
							transfer->peer->sendPack(request);
							network->getContext().restart();
							network->getContext().run_for(std::chrono::seconds(2));
							ASSERT_NE(transfer->archiveChunk, nullptr);
							const auto & chunk = *transfer->archiveChunk;
							ASSERT_TRUE(chunk.granted);
							ASSERT_EQ(chunk.rootId, root);
							ASSERT_EQ(chunk.sha256, offer->second.sha256);
							ASSERT_EQ(chunk.totalBytes, offer->second.bytes);
							ASSERT_EQ(chunk.offset, request.offset);
							ASSERT_FALSE(chunk.data.empty());
							ASSERT_LE(chunk.data.size(), 64U * 1024U);
							ASSERT_LE(chunk.data.size(), static_cast<std::uint64_t>(offer->second.bytes) - archiveOffset);
							received.write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
							ASSERT_TRUE(received.good());
							archiveOffset += chunk.data.size();
							transfer->archiveChunk.reset();
						}
						received.close();
						ASSERT_TRUE(received.good());
						ASSERT_TRUE(LanModArchiveCache::publishVerifiedArchive(fullRoomCache, root, offer->second.sha256, receivedPath));
						ASSERT_TRUE(LanModPackageStage::stageVerifiedArchive(fullRoomCache, root, offer->second.sha256));
						ASSERT_FALSE(std::filesystem::exists(fullRoomCache / "Mods" / root));
						intentionalArchivePayload += archiveOffset;
						fullRoomExpected.emplace(root, offer->second.sha256);
						if(fullRoomExpected.size() == 1 && roots.size() > 1)
						{
							// Stop after the first verified package, then refresh while the room is still full.
							ASSERT_TRUE(closeAndDrain(fullLobbyTransfer));
							ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(fullRoomCache, fullRoomFingerprint));
							ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(fullRoomCache, root, offer->second.sha256));
							if(hostLog)
								ASSERT_EQ(hostPayloadBytes(), payloadBeforeFullRoomTransfer + intentionalArchivePayload);
							PreviewGuest stoppedPreview(true);
							network->getContext().restart();
							network->connectToRemote(stoppedPreview, hostAddress, static_cast<std::uint16_t>(port));
							network->getContext().run_for(std::chrono::seconds(4));
							ASSERT_TRUE(stoppedPreview.error.empty()) << stoppedPreview.error;
							const auto * refreshed = dynamic_cast<LobbyModSyncPreview *>(stoppedPreview.response.get());
							ASSERT_NE(refreshed, nullptr);
							ASSERT_FALSE(refreshed->acceptingPlayers);
							ASSERT_EQ(refreshed->participantNames, stillFull->participantNames);
							ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(refreshed->mods, refreshed->archives), fullRoomFingerprint);
							ModListVerificationStatus retryMissing;
							for(const auto & id : roots)
								retryMissing.emplace(id, ModVerificationStatus::NOT_INSTALLED);
							const auto availability = ModVerificationInfo::inspectHostArchiveAvailability(retryMissing, refreshed->archives, fullRoomCache);
							ASSERT_EQ(availability.at(root), LanArchivePreviewState::VERIFIED_IN_CACHE);
							std::uint64_t remainingBytes = 0;
							for(const auto & id : roots)
								if(id != root)
								{
									ASSERT_EQ(availability.at(id), LanArchivePreviewState::OFFERED_BY_HOST);
									remainingBytes += static_cast<std::uint64_t>(refreshed->archives.at(id).bytes);
								}
							ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availability, refreshed->archives), remainingBytes);
							ASSERT_TRUE(closeAndDrain(stoppedPreview));
							retriedFullLobbyTransfer.archiveOnly = true;
							retriedFullLobbyTransfer.uuid = fullLobbyTransfer.uuid;
							network->getContext().restart();
							network->connectToRemote(retriedFullLobbyTransfer, hostAddress, static_cast<std::uint16_t>(port));
							network->getContext().run_for(std::chrono::seconds(4));
							ASSERT_TRUE(retriedFullLobbyTransfer.joined) << retriedFullLobbyTransfer.error;
							ASSERT_EQ(retriedFullLobbyTransfer.assignedHostId, originalHostId);
							transfer = &retriedFullLobbyTransfer;
						}
					}
					// Simulate the player's explicit approval after all offered packages are verified.
					ASSERT_TRUE(LanModArchiveCache::rememberApprovedHostOffer(fullRoomCache, fullRoomFingerprint));
					if(hostLog)
					{
						ASSERT_EQ(hostPayloadBytes(), payloadBeforeFullRoomTransfer + intentionalArchivePayload);
						if(transfer == &retriedFullLobbyTransfer)
							RecordProperty("fullRoomInterruptedRetryOnlyMissingPayload", "passed");
					}

					PreviewGuest duringFullTransfer(true);
					network->getContext().restart();
					network->connectToRemote(duringFullTransfer, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(4));
					ASSERT_TRUE(duringFullTransfer.error.empty()) << duringFullTransfer.error;
					const auto * fullLobby = dynamic_cast<LobbyModSyncPreview *>(duringFullTransfer.response.get());
					ASSERT_NE(fullLobby, nullptr);
					EXPECT_FALSE(fullLobby->acceptingPlayers);
					EXPECT_EQ(fullLobby->participantNames, stillFull->participantNames);
					EXPECT_EQ(resumedConnection.otherJoinNotifications, guestNotifications);
					ASSERT_TRUE(closeAndDrain(duringFullTransfer)) << "duringFullTransfer disconnect callback not delivered";
					ASSERT_TRUE(closeAndDrain(*transfer)) << "full-room archive transfer disconnect callback not delivered";
					network->getContext().restart();
					network->getContext().run_for(std::chrono::seconds(2));
				}
			}
			// A full room must reopen after a guest leaves. Rejoin using the
			// same player identity and take the released seat into gameplay.
			JoinGuest * playingGuest = &concurrentPlayer;
			if(chosenMap->amountOfHumanControllablePlayers == 3)
			{
				const auto previousClientId = concurrentPlayer.assignedClientId;
				concurrentPlayer.connection->close();
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));

				PreviewGuest afterDeparture(true);
				network->getContext().restart();
				network->connectToRemote(afterDeparture, resumedTarget->hostname, resumedTarget->port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(afterDeparture.error.empty()) << afterDeparture.error;
				const auto * reopened = dynamic_cast<LobbyModSyncPreview *>(afterDeparture.response.get());
				ASSERT_NE(reopened, nullptr);
				ASSERT_TRUE(reopened->acceptingPlayers) << "Departing guest did not release a LAN seat";
				EXPECT_EQ(reopened->humanPlayerSlots, 3U);
				EXPECT_EQ(reopened->participantNames.size(), 2U);
				ASSERT_FALSE(reopened->hostAccountDisplayName.empty());
				EXPECT_EQ(reopened->getJoinAvailability(1), JoinAvailability::OPEN);
				EXPECT_EQ(reopened->getJoinAvailability(2), JoinAvailability::FULL);
				EXPECT_EQ(reopened->getJoinAvailability(3), JoinAvailability::GROUP_TOO_LARGE);
				EXPECT_EQ(reopened->getJoinAvailability(4), JoinAvailability::GROUP_TOO_LARGE);
				EXPECT_EQ(occupied->getJoinAvailability(1), JoinAvailability::FULL);
				EXPECT_EQ(occupied->getJoinAvailability(3), JoinAvailability::GROUP_TOO_LARGE);
				EXPECT_TRUE(reopened->hasCapacityFor(1));
				EXPECT_FALSE(reopened->hasCapacityFor(2))
					<< "A single free seat must not allow a two-player local group to prepare LAN mods";
				EXPECT_EQ(std::count(reopened->participantNames.begin(), reopened->participantNames.end(),
					resumedConnection.playerName), 1);
				EXPECT_EQ(std::count(reopened->participantNames.begin(), reopened->participantNames.end(),
					concurrentPlayer.playerName), 0);
				ASSERT_TRUE(closeAndDrain(afterDeparture)) << "afterDeparture disconnect callback not delivered";

				PreviewGuest legacyAfterDeparture(false);
				network->getContext().restart();
				network->connectToRemote(legacyAfterDeparture, resumedTarget->hostname, resumedTarget->port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(legacyAfterDeparture.error.empty()) << legacyAfterDeparture.error;
				const auto * legacyReopened = dynamic_cast<LobbyModsCheck *>(legacyAfterDeparture.response.get());
				ASSERT_NE(legacyReopened, nullptr);
				EXPECT_EQ(dynamic_cast<LobbyModSyncPreview *>(legacyAfterDeparture.response.get()), nullptr);
				EXPECT_EQ(legacyReopened->participantNames, reopened->participantNames);
				ASSERT_TRUE(closeAndDrain(legacyAfterDeparture)) << "legacyAfterDeparture disconnect callback not delivered";

				// The same negotiated player can retry after a fresh preview shows a
				// free seat. Capacity changes must not invalidate an identical mod
				// offer or require another archive download.
				const auto reopenedFingerprint = ModVerificationInfo::fingerprintLanHostOffer(reopened->mods, reopened->archives);
				ASSERT_EQ(reopenedFingerprint, fullRoomFingerprint);
				if(requiredMod)
				{
					ModListVerificationStatus missing;
					std::uint64_t expectedPayload = 0;
					ASSERT_TRUE(fullRoomExpected.contains(requiredMod));
					if(secondMod)
						ASSERT_TRUE(fullRoomExpected.contains(secondMod));
					for(const auto & [root, digest] : fullRoomExpected)
					{
						missing.emplace(root, ModVerificationStatus::NOT_INSTALLED);
						const auto & offer = reopened->archives.at(root);
						ASSERT_EQ(offer.sha256, digest);
						ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(fullRoomCache, root, digest));
						expectedPayload += static_cast<std::uint64_t>(offer.bytes);
					}
					if(secondSubmod)
						missing.emplace(secondSubmod, ModVerificationStatus::NOT_INSTALLED);
					const auto available = ModVerificationInfo::inspectHostArchiveAvailability(missing, reopened->archives, fullRoomCache);
					ASSERT_EQ(available.size(), fullRoomExpected.size());
					for(const auto & [root, digest] : fullRoomExpected)
						ASSERT_EQ(available.at(root), LanArchivePreviewState::VERIFIED_IN_CACHE);
					EXPECT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(available, reopened->archives), 0U);
					ASSERT_EQ(intentionalArchivePayload, expectedPayload);
					ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(fullRoomCache, reopenedFingerprint));
#if defined(__linux__) && !defined(VCMI_MOBILE)
					if(!cacheMatchRequested && !std::getenv("VCMI_LAN_TEST_GUI_CLIENT")
						&& std::string(requiredMod) == "lan-ci-fixture" && secondMod && std::string(secondMod) == "lan-ci-extra")
					{
						const auto payloadBeforeMount = hostLog ? hostPayloadBytes() : 0;
						const LanRejoinTarget fullRoomTarget{resumedTarget->hostname, resumedTarget->port, true,
							{"LAN full-room cache guest"}, false, reopenedFingerprint};
						unsigned int fullRoomJoins = 0;
						const auto registrationsBeforeMount = host.observedGuestNames.size();
						const auto verifyFullRoomJoin = [&](const LanRejoinTarget & target)
						{
							PreviewGuest preview(target.previewCapability);
							network->getContext().restart();
							network->connectToRemote(preview, target.hostname, target.port);
							network->getContext().run_for(std::chrono::seconds(4));
							ASSERT_TRUE(preview.error.empty()) << preview.error;
							const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
							ASSERT_NE(room, nullptr);
							ASSERT_EQ(room->getJoinAvailability(1), JoinAvailability::OPEN);
							ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(room->mods, room->archives),
								target.approvedHostModsSha256);
							ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(fullRoomCache, target.approvedHostModsSha256));
							const auto cached = ModVerificationInfo::inspectHostArchiveAvailability(missing, room->archives, fullRoomCache);
							ASSERT_EQ(cached.size(), fullRoomExpected.size());
							for(const auto & [root, digest] : fullRoomExpected)
							{
								ASSERT_EQ(room->archives.at(root).sha256, digest);
								ASSERT_EQ(cached.at(root), LanArchivePreviewState::VERIFIED_IN_CACHE);
							}
							ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(cached, room->archives), 0U);
							ASSERT_TRUE(closeAndDrain(preview));

							JoinGuest guest;
							guest.playerName = target.playerNames.front();
							guest.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
								+ target.approvedHostModsSha256 + ":00000000-0000-4000-8000-000000000210";
							network->getContext().restart();
							network->connectToRemote(guest, target.hostname, target.port);
							network->getContext().run_for(std::chrono::seconds(4));
							ASSERT_TRUE(guest.joined) << guest.error;
							ASSERT_EQ(guest.assignedHostId, originalHostId);
							ASSERT_EQ(host.observedGuestNames.size(), registrationsBeforeMount + ++fullRoomJoins);
							ASSERT_EQ(host.observedGuestNames.back(), guest.playerName);
							ASSERT_EQ(guest.archiveChunk, nullptr);
							ASSERT_TRUE(closeAndDrain(guest));
							network->getContext().restart();
							network->getContext().run_for(std::chrono::seconds(2));
							if(hostLog)
								ASSERT_EQ(hostPayloadBytes(), payloadBeforeMount);
						};
						ASSERT_NO_FATAL_FAILURE(verifyDesktopClientMountAndRecovery(requiredMod, fullRoomCache,
							fullRoomExpected.at(requiredMod), verifyFullRoomJoin, {{secondMod, fullRoomExpected.at(secondMod)}}, fullRoomTarget));
						ASSERT_EQ(fullRoomJoins, 2U);
						for(const auto & [root, digest] : fullRoomExpected)
						{
							ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(fullRoomCache, root, digest));
							ASSERT_FALSE(std::filesystem::exists(fullRoomCache / "Mods" / root));
						}
						if(hostLog)
						{
							ASSERT_EQ(hostPayloadBytes(), payloadBeforeMount);
							RecordProperty("fullRoomDesktopRepeatJoinZeroPayload", "passed");
						}
						RecordProperty("fullRoomDesktopMountRecovery", "passed");
					}
#endif
					RecordProperty("fullRoomNegotiatedArchiveCacheReady", "passed");
				}
				std::optional<std::uint64_t> beforeNegotiatedRetry;
				if(hostLog)
					beforeNegotiatedRetry = hostPayloadBytes();
				JoinGuest retryNegotiated;
				retryNegotiated.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
					+ reopenedFingerprint + ":" + rejectedNegotiatedUuid;
				retryNegotiated.playerName = rejectedNegotiatedName;
				network->getContext().restart();
				network->connectToRemote(retryNegotiated, resumedTarget->hostname, resumedTarget->port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(retryNegotiated.joined) << retryNegotiated.error;
				EXPECT_EQ(retryNegotiated.assignedHostId, originalHostId);

				PreviewGuest afterNegotiatedRetry(true);
				network->getContext().restart();
				network->connectToRemote(afterNegotiatedRetry, resumedTarget->hostname, resumedTarget->port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(afterNegotiatedRetry.error.empty()) << afterNegotiatedRetry.error;
				const auto * negotiatedRoom = dynamic_cast<LobbyModSyncPreview *>(afterNegotiatedRetry.response.get());
				ASSERT_NE(negotiatedRoom, nullptr);
				EXPECT_EQ(negotiatedRoom->getJoinAvailability(1), JoinAvailability::FULL);
				EXPECT_EQ(negotiatedRoom->participantNames.size(), 3U);
				EXPECT_EQ(std::count(negotiatedRoom->participantNames.begin(), negotiatedRoom->participantNames.end(),
					rejectedNegotiatedName), 1);
				EXPECT_EQ(ModVerificationInfo::fingerprintLanHostOffer(negotiatedRoom->mods, negotiatedRoom->archives), fullRoomFingerprint);
				EXPECT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), rejectedNegotiatedName), 1);
				EXPECT_EQ(retryNegotiated.archiveChunk, nullptr);
				if(beforeNegotiatedRetry)
					EXPECT_EQ(hostPayloadBytes(), *beforeNegotiatedRetry);
				ASSERT_TRUE(closeAndDrain(afterNegotiatedRetry));
				ASSERT_TRUE(closeAndDrain(retryNegotiated));
				network->getContext().restart();
				network->getContext().run_for(std::chrono::seconds(2));
				// Only attest to zero payload when actual server telemetry was available.
				if(beforeNegotiatedOverflow && beforeNegotiatedRetry)
					RecordProperty("negotiatedRegistrationRejectedThenZeroPayloadRetry", "passed");

				if(!cacheMatchRequested)
				{
					JoinGuest retryRejectedLegacy;
					retryRejectedLegacy.uuid = rejectedLegacyUuid;
					retryRejectedLegacy.playerName = rejectedLegacyName;
					network->getContext().restart();
					network->connectToRemote(retryRejectedLegacy, resumedTarget->hostname, resumedTarget->port);
					network->getContext().run_for(std::chrono::seconds(4));
					ASSERT_TRUE(retryRejectedLegacy.joined) << retryRejectedLegacy.error;
					EXPECT_EQ(retryRejectedLegacy.assignedHostId, originalHostId);

					PreviewGuest afterLegacyRetry(true);
					network->getContext().restart();
					network->connectToRemote(afterLegacyRetry, resumedTarget->hostname, resumedTarget->port);
					network->getContext().run_for(std::chrono::seconds(4));
					ASSERT_TRUE(afterLegacyRetry.error.empty()) << afterLegacyRetry.error;
					const auto * legacyRetryRoom = dynamic_cast<LobbyModSyncPreview *>(afterLegacyRetry.response.get());
					ASSERT_NE(legacyRetryRoom, nullptr);
					EXPECT_FALSE(legacyRetryRoom->acceptingPlayers);
					EXPECT_EQ(legacyRetryRoom->participantNames.size(), 3U);
					EXPECT_EQ(std::count(legacyRetryRoom->participantNames.begin(), legacyRetryRoom->participantNames.end(),
						rejectedLegacyName), 1);
					ASSERT_TRUE(closeAndDrain(afterLegacyRetry)) << "afterLegacyRetry disconnect callback not delivered";
					ASSERT_TRUE(closeAndDrain(retryRejectedLegacy)) << "retryRejectedLegacy disconnect callback not delivered";
					network->getContext().restart();
					network->getContext().run_for(std::chrono::seconds(2));
					RecordProperty("rejectedLegacyGuestReclaimedSeat", "passed");
				}

				JoinGuest oversizedGroup;
				oversizedGroup.uuid = "00000000-0000-4000-8000-000000000097";
				oversizedGroup.playerName = "LAN group first player";
				oversizedGroup.additionalPlayerNames = {"LAN group second player"};
				network->getContext().restart();
				network->connectToRemote(oversizedGroup, resumedTarget->hostname, resumedTarget->port);
				network->getContext().run_for(std::chrono::seconds(3));
				EXPECT_FALSE(oversizedGroup.joined) << "Server admitted a two-player group into one remaining seat";
				ASSERT_TRUE(closeAndDrain(oversizedGroup)) << "Oversized group disconnect callback not delivered";

				rejoinedPlayer.uuid = concurrentPlayer.uuid;
				rejoinedPlayer.playerName = concurrentPlayer.playerName;
				auto matchTarget = *resumedTarget;
				if(cacheMatchRequested)
				{
					// Use the endpoint and approved offer read from the recovered desktop profile.
					matchTarget = *recoveredCacheMatchTarget;
					ASSERT_EQ(matchTarget.playerNames, std::vector<std::string>{concurrentPlayer.playerName});
					ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(reopened->mods, reopened->archives),
						matchTarget.approvedHostModsSha256);
					ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(recoveredCacheMatchData, matchTarget.approvedHostModsSha256));
					for(const auto & root : {std::string(requiredMod), std::string(secondMod)})
					{
						ASSERT_TRUE(reopened->archives.contains(root));
						if(mixedMatchRequested && root == requiredMod)
						{
							ASSERT_TRUE(std::filesystem::is_regular_file(recoveredCacheMatchData / "Mods" / root / "mod.json"));
							ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(recoveredCacheMatchData, root, reopened->archives.at(root).sha256));
						}
						else
						{
							ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(recoveredCacheMatchData, root, reopened->archives.at(root).sha256));
							ASSERT_FALSE(std::filesystem::exists(recoveredCacheMatchData / "Mods" / root));
						}
					}
					rejoinedPlayer.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
						+ matchTarget.approvedHostModsSha256 + ":" + concurrentPlayer.uuid;
				}
				network->getContext().restart();
				network->connectToRemote(rejoinedPlayer, matchTarget.hostname, matchTarget.port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(rejoinedPlayer.joined) << "Guest could not reclaim the released LAN seat: " << rejoinedPlayer.error;
				EXPECT_NE(rejoinedPlayer.assignedClientId, previousClientId);
				EXPECT_EQ(rejoinedPlayer.assignedHostId, originalHostId);

				PreviewGuest afterRejoin(true);
				network->getContext().restart();
				network->connectToRemote(afterRejoin, resumedTarget->hostname, resumedTarget->port);
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(afterRejoin.error.empty()) << afterRejoin.error;
				const auto * refilled = dynamic_cast<LobbyModSyncPreview *>(afterRejoin.response.get());
				ASSERT_NE(refilled, nullptr);
				EXPECT_FALSE(refilled->acceptingPlayers);
				EXPECT_EQ(refilled->participantNames.size(), 3U);
				for(const auto & name : {"LAN integration host", "LAN integration guest", "LAN concurrent guest"})
					EXPECT_EQ(std::count(refilled->participantNames.begin(), refilled->participantNames.end(), name), 1);
				ASSERT_TRUE(closeAndDrain(afterRejoin)) << "afterRejoin disconnect callback not delivered";
				playingGuest = &rejoinedPlayer;
			}
			auto & playingConcurrentPlayer = *playingGuest;

			if(installedJoinPayload)
				ASSERT_EQ(hostPayloadBytes(), *installedJoinPayload + intentionalArchivePayload)
					<< "Unexpected archive bytes before gameplay (excluding the explicit archive-only request)";

			// A guest may still be previewing or preparing mods while the host starts.
			PreviewGuest pendingPreview(true);
			JoinGuest pendingArchive;
			pendingArchive.archiveOnly = true;
			pendingArchive.uuid = "00000000-0000-4000-8000-000000000096";
			network->getContext().restart();
			network->connectToRemote(pendingPreview, hostAddress, static_cast<std::uint16_t>(port));
			network->connectToRemote(pendingArchive, hostAddress, static_cast<std::uint16_t>(port));
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_NE(dynamic_cast<LobbyModSyncPreview *>(pendingPreview.response.get()), nullptr);
			ASSERT_TRUE(pendingArchive.joined) << pendingArchive.error;
			ASSERT_FALSE(pendingPreview.disconnected);
			ASSERT_FALSE(pendingArchive.disconnected) << pendingArchive.disconnectReason;

			// A map with a valid header but missing contents passes the lobby
			// preflight and fails during actual server-side game initialization.
			auto unavailableMap = std::make_shared<CMapInfo>();
			ASSERT_NO_THROW(unavailableMap->mapInit(mapResource));
			unavailableMap->fileURI = "MAPS/LAN-VALIDATION-MISSING-MAP-CONTENT.H3M";
			LobbySetMap selectUnavailable;
			selectUnavailable.mapInfo = unavailableMap;
			host.peer->sendPack(selectUnavailable);
			const auto hostMessagesBeforeLoadFailure = host.lobbyMessages;
			const auto resumedMessagesBeforeLoadFailure = resumedConnection.lobbyMessages;
			const auto concurrentMessagesBeforeLoadFailure = playingConcurrentPlayer.lobbyMessages;
			LobbyPrepareStartGame prepareUnavailable;
			host.peer->sendPack(prepareUnavailable);
			LobbyStartGame startUnavailable;
			host.peer->sendPack(startUnavailable);
			const auto failedLoadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			network->getContext().restart();
			while((host.lobbyMessages == hostMessagesBeforeLoadFailure
				|| resumedConnection.lobbyMessages == resumedMessagesBeforeLoadFailure
				|| playingConcurrentPlayer.lobbyMessages == concurrentMessagesBeforeLoadFailure)
				&& std::chrono::steady_clock::now() < failedLoadDeadline)
				network->getContext().run_one_for(std::chrono::milliseconds(100));
			ASSERT_GT(host.lobbyMessages, hostMessagesBeforeLoadFailure);
			ASSERT_GT(resumedConnection.lobbyMessages, resumedMessagesBeforeLoadFailure);
			ASSERT_GT(playingConcurrentPlayer.lobbyMessages, concurrentMessagesBeforeLoadFailure);
			ASSERT_FALSE(host.receivedInitializedStart);
			ASSERT_FALSE(resumedConnection.receivedInitializedStart);
			ASSERT_FALSE(playingConcurrentPlayer.receivedInitializedStart);

			// Restore the real map on the same connection. The server processes
			// this request after the failed initialization and its progress thread.
			LobbySetMap restoreSelectedMap;
			restoreSelectedMap.mapInfo = chosenMap;
			host.peer->sendPack(restoreSelectedMap);
			// Keep sequential coverage in the Linux mixed match.
			const bool windowsTimedMatch = !cacheMatchRequested
				&& std::getenv("VCMI_LAN_TEST_WINDOWS_MATCH_HOST_PID");
			const bool simultaneousTimedMatch = windowsTimedMatch || (cacheMatchRequested && !mixedMatchRequested
				&& std::getenv("VCMI_LAN_TEST_CACHE_MATCH_HOST_PID"));
			if(simultaneousTimedMatch)
			{
				LobbySetSimturns simturns;
				simturns.simturnsInfo.requiredTurns = 3;
				simturns.simturnsInfo.optionalTurns = 3;
				host.peer->sendPack(simturns);
				LobbySetTurnTime timer;
				timer.turnTimerInfo.turnTimer = 300000;
				host.peer->sendPack(timer);
				playingConcurrentPlayer.turnConfirmation.deferred = true;
			}
			network->getContext().restart();
			network->getContext().run_for(std::chrono::seconds(2));
			const auto completeProgress = std::numeric_limits<unsigned char>::max();
			EXPECT_NE(host.lastLoadProgress, completeProgress);
			EXPECT_NE(resumedConnection.lastLoadProgress, completeProgress);
			EXPECT_NE(playingConcurrentPlayer.lastLoadProgress, completeProgress);
			EXPECT_FALSE(pendingPreview.disconnected);
			EXPECT_FALSE(pendingArchive.disconnected);

			// Keep a real discovery guest open across the host's retry and game
			// startup. A failed initialization must still leave a discoverable
			// lobby, whereas entering gameplay must retire the advertised room.
			NetworkContext playingDiscoveryContext;
			bool lobbyDiscovered = false;
			bool lobbyExpired = false;
			auto playingDiscovery = std::make_shared<ServerDiscovery>(playingDiscoveryContext,
				[&](const DiscoveredServer & entry)
				{
					if(entry.address != discoveredHost->address || entry.port != discoveredHost->port)
						return;
					lobbyDiscovered = entry.available;
					if(!entry.available)
						lobbyExpired = true;
				}, discoveryProbeTarget);
			const auto stopPlayingDiscovery = vstd::makeScopeGuard([&]()
			{
				playingDiscovery->abort();
				playingDiscoveryContext.restart();
				playingDiscoveryContext.poll();
			});
			playingDiscovery->start();
			playingDiscoveryContext.run_for(std::chrono::seconds(2));
			ASSERT_TRUE(lobbyDiscovered) << "Host disappeared from discovery after failed map initialization";

			// A retry must send a fresh prepare and finish loading for every playing peer.
			const auto hostPreparationsBeforeRetry = host.startPreparations;
			const auto resumedPreparationsBeforeRetry = resumedConnection.startPreparations;
			const auto concurrentPreparationsBeforeRetry = playingConcurrentPlayer.startPreparations;
			LobbyPrepareStartGame prepareSelectedMap;
			host.peer->sendPack(prepareSelectedMap);
			LobbyStartGame start;
			host.peer->sendPack(start);
			const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			network->getContext().restart();
			while((!host.receivedInitializedStart || !resumedConnection.receivedInitializedStart
				|| !playingConcurrentPlayer.receivedInitializedStart)
				&& std::chrono::steady_clock::now() < startDeadline)
			{
				playingDiscoveryContext.restart();
				playingDiscoveryContext.poll();
				network->getContext().run_one_for(std::chrono::milliseconds(100));
			}
			EXPECT_TRUE(host.receivedInitializedStart) << "Production server did not initialize the LAN game";
			EXPECT_TRUE(resumedConnection.receivedInitializedStart)
				<< "Prepared LAN guest did not receive the initialized game state";
			EXPECT_TRUE(playingConcurrentPlayer.receivedInitializedStart)
				<< "Second LAN guest did not receive the initialized game state";
			EXPECT_EQ(host.startPreparations, hostPreparationsBeforeRetry + 1);
			EXPECT_EQ(resumedConnection.startPreparations, resumedPreparationsBeforeRetry + 1);
			EXPECT_EQ(playingConcurrentPlayer.startPreparations, concurrentPreparationsBeforeRetry + 1);
			const auto finishedLoading = std::numeric_limits<unsigned char>::max();
			EXPECT_EQ(host.loadProgressAtStart, finishedLoading);
			EXPECT_EQ(resumedConnection.loadProgressAtStart, finishedLoading)
				<< "Prepared guest did not receive completed loading progress before game state";
			EXPECT_EQ(playingConcurrentPlayer.loadProgressAtStart, finishedLoading)
				<< "Legacy guest did not receive completed loading progress before game state";
			network->getContext().restart();
			const auto retireDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while((!pendingPreview.disconnected || !pendingArchive.disconnected)
				&& std::chrono::steady_clock::now() < retireDeadline)
				network->getContext().run_one_for(std::chrono::milliseconds(50));
			EXPECT_TRUE(pendingPreview.disconnected) << "Preview socket stayed open after gameplay start";
			EXPECT_TRUE(pendingArchive.disconnected) << "Archive-only guest stayed connected after gameplay start";
			EXPECT_EQ(pendingArchive.startPreparations, 0U);
			EXPECT_FALSE(pendingArchive.lastLoadProgress.has_value());
			EXPECT_FALSE(pendingArchive.receivedInitializedStart);
			EXPECT_EQ(host.initializedPlayableHeroes, 3U);
			EXPECT_EQ(resumedConnection.initializedPlayableHeroes, 3U);
			EXPECT_EQ(playingConcurrentPlayer.initializedPlayableHeroes, 3U)
				<< "Both LAN guests must receive their playable starting heroes";
			// The initialized lobby state is not yet a gameplay turn. Confirm
			// that the production server starts turn order and broadcasts the
			// first actual gameplay packet to host and both independently joined guests.
			network->getContext().restart();
			const auto firstTurnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
			while((host.notifiedGameplayTurns.empty() || resumedConnection.notifiedGameplayTurns.empty()
				|| playingConcurrentPlayer.notifiedGameplayTurns.empty())
				&& std::chrono::steady_clock::now() < firstTurnDeadline)
				network->getContext().run_one_for(std::chrono::milliseconds(50));
			ASSERT_FALSE(host.notifiedGameplayTurns.empty())
				<< "Independent vcmiserver never started the first gameplay turn";
			ASSERT_FALSE(resumedConnection.notifiedGameplayTurns.empty())
				<< "Prepared LAN guest never received a real gameplay turn";
			ASSERT_FALSE(playingConcurrentPlayer.notifiedGameplayTurns.empty())
				<< "Second LAN guest never received a real gameplay turn";
			const auto firstPlayer = *host.notifiedGameplayTurns.begin();
			EXPECT_TRUE(resumedConnection.notifiedGameplayTurns.contains(firstPlayer));
			EXPECT_TRUE(playingConcurrentPlayer.notifiedGameplayTurns.contains(firstPlayer));

			// Keep the started game idle across two 10-second TCP heartbeat intervals
			// before sending gameplay requests. A prepared guest must not stall when
			// the player spends time reading the map before taking the first turn.
			const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(22);
			while(std::chrono::steady_clock::now() < idleDeadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(100));
				ASSERT_FALSE(resumedConnection.disconnected) << "Prepared guest disconnected during gameplay idle";
				ASSERT_FALSE(playingConcurrentPlayer.disconnected) << "Second guest disconnected during gameplay idle";
				playingDiscoveryContext.restart();
				playingDiscoveryContext.poll();
			}
			ASSERT_TRUE(lobbyExpired) << "Open discovery list never retired the now-playing host";
			ASSERT_FALSE(lobbyDiscovered) << "Playing host still appears as a joinable LAN lobby";
			RecordProperty("liveDiscoveryRetiresPlayingHost", "passed");
			playingDiscovery->abort();
			playingDiscoveryContext.restart();
			playingDiscoveryContext.poll();

			// A live turn must accept an actual gameplay request, not just broadcast
			// a turn-start packet. Prefer the relaunched guest when its turn is active.
			struct ActiveTurnClient
			{
				GameConnection * peer;
				std::optional<PlayerColor> ownColor;
				const std::set<PlayerColor> * startedTurns;
				std::optional<bool> * appliedResult;
			};
			const std::array<ActiveTurnClient, 3> players{{
				{resumedConnection.peer.get(), resumedConnection.ownedGameplayColor,
					&resumedConnection.notifiedGameplayTurns, &resumedConnection.endTurnAccepted},
				{host.peer.get(), host.ownedGameplayColor,
					&host.notifiedGameplayTurns, &host.endTurnAccepted},
				{playingConcurrentPlayer.peer.get(), playingConcurrentPlayer.ownedGameplayColor,
					&playingConcurrentPlayer.notifiedGameplayTurns, &playingConcurrentPlayer.endTurnAccepted}
			}};
			std::set<PlayerColor> ownedPlayers;
			for(const auto & client : players)
			{
				ASSERT_TRUE(client.ownColor.has_value())
					<< "Each independent LAN client must own one of the playable human slots";
				ownedPlayers.insert(*client.ownColor);
			}
			ASSERT_EQ(ownedPlayers.size(), players.size())
				<< "The three LAN connections must own different player colors";

			// Chat remains available independently of turn ownership and confirmation.
			const auto verifyGameplayChat = [&](uint32_t day)
			{
				const std::string prefix = "LAN day " + std::to_string(day) + " ";
				const std::array<std::pair<PlayerColor, std::string>, 3> messages{{
					{*players[0].ownColor, prefix + "prepared guest chat"},
					{*players[1].ownColor, prefix + "host chat"},
					{*players[2].ownColor, prefix + "second guest chat"}
				}};
				for(std::size_t i = 0; i < messages.size(); ++i)
				{
					PlayerMessage chat(messages[i].second, ObjectInstanceID(-1));
					chat.player = messages[i].first;
					chat.requestID = static_cast<uint32_t>(90 + (day - 1) * messages.size() + i);
					players[i].peer->sendPack(chat);
				}
				const auto allMessagesReceived = [&]()
				{
					for(const auto * received : {&host.observedChat, &resumedConnection.observedChat,
						&playingConcurrentPlayer.observedChat})
						for(const auto & message : messages)
							if(std::find(received->begin(), received->end(), message) == received->end())
								return false;
					return true;
				};
				const auto chatDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				network->getContext().restart();
				while(!allMessagesReceived() && std::chrono::steady_clock::now() < chatDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(allMessagesReceived()) << "Gameplay chat did not reach all three LAN clients";
				for(const auto * received : {&host.observedChat, &resumedConnection.observedChat,
					&playingConcurrentPlayer.observedChat})
					for(const auto & message : messages)
						EXPECT_EQ(std::count(received->begin(), received->end(), message), 1)
							<< "Missing or duplicate gameplay chat: " << message.second;
				ASSERT_FALSE(host.disconnected);
				ASSERT_FALSE(resumedConnection.disconnected);
				ASSERT_FALSE(playingConcurrentPlayer.disconnected);
				RecordProperty(day == 1 ? "realGameplayChatRoundTrip" : "realGameplayChatDayTwoRoundTrip", "passed");
			};

			if(simultaneousTimedMatch)
			{
				const auto allTurnsStarted = [&]()
				{
					for(const auto color : ownedPlayers)
						if(!host.notifiedGameplayTurns.contains(color)
							|| !resumedConnection.notifiedGameplayTurns.contains(color)
							|| !playingConcurrentPlayer.notifiedGameplayTurns.contains(color))
							return false;
					return true;
				};
				network->getContext().restart();
				const auto simultaneousDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				while(!allTurnsStarted() && std::chrono::steady_clock::now() < simultaneousDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(allTurnsStarted()) << "All three peers must see simultaneous human turns before any ends";
				ASSERT_TRUE(host.completedGameplayTurns.empty());
				ASSERT_TRUE(resumedConnection.completedGameplayTurns.empty());
				ASSERT_TRUE(playingConcurrentPlayer.completedGameplayTurns.empty());

				// The second guest has not accepted its timed turn. The other
				// two connections must still be able to confirm their own turns.
				const auto confirmationDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				network->getContext().restart();
				while((host.turnConfirmation.accepted.size() != 1
					|| resumedConnection.turnConfirmation.accepted.size() != 1)
					&& std::chrono::steady_clock::now() < confirmationDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_EQ(host.turnConfirmation.accepted.size(), 1U);
				ASSERT_EQ(resumedConnection.turnConfirmation.accepted.size(), 1U);
				ASSERT_TRUE(playingConcurrentPlayer.turnConfirmation.pending.has_value());
				ASSERT_TRUE(playingConcurrentPlayer.turnConfirmation.accepted.empty());

				const auto delayedColor = *playingConcurrentPlayer.ownedGameplayColor;
				const auto observesTimer = [&](PlayerColor color, bool running)
				{
					for(const auto * timers : {&host.observedTurnTimers,
						&resumedConnection.observedTurnTimers, &playingConcurrentPlayer.observedTurnTimers})
					{
						const auto found = timers->find(color);
						if(found == timers->end())
							return false;
						const auto & timer = found->second;
						if(timer.isActive != running || timer.isBattle)
							return false;
						if(running ? (timer.turnTimer <= 0 || timer.turnTimer >= 300000)
							: timer.turnTimer != 300000)
							return false;
					}
					return true;
				};
				const auto independentCountdown = [&]()
				{
					return observesTimer(*host.ownedGameplayColor, true)
						&& observesTimer(*resumedConnection.ownedGameplayColor, true)
						&& observesTimer(delayedColor, false);
				};
				const auto timerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				network->getContext().restart();
				while(!independentCountdown() && std::chrono::steady_clock::now() < timerDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(independentCountdown())
					<< "All peers must see confirmed players' clocks count down while the unconfirmed clock stays paused";
				ASSERT_TRUE(playingConcurrentPlayer.turnConfirmation.pending.has_value());
				ASSERT_NO_FATAL_FAILURE(verifyGameplayChat(1));
				ASSERT_TRUE(playingConcurrentPlayer.turnConfirmation.pending.has_value())
					<< "Chat must not accept the delayed guest's pending turn";
				ASSERT_TRUE(playingConcurrentPlayer.turnConfirmation.accepted.empty());
				RecordProperty("gameplayChatWhileTurnConfirmationPending", "passed");
				playingConcurrentPlayer.turnConfirmation.deferred = false;
				playingConcurrentPlayer.turnConfirmation.submit(*playingConcurrentPlayer.peer,
					*playingConcurrentPlayer.ownedGameplayColor);
				const auto delayedDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				network->getContext().restart();
				while(playingConcurrentPlayer.turnConfirmation.accepted.empty()
					&& std::chrono::steady_clock::now() < delayedDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_EQ(playingConcurrentPlayer.turnConfirmation.accepted.size(), 1U);
				const auto resumeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				network->getContext().restart();
				while(!observesTimer(delayedColor, true) && std::chrono::steady_clock::now() < resumeDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(observesTimer(delayedColor, true))
					<< "All peers must receive countdown updates after the delayed guest confirms";
				ASSERT_FALSE(host.turnConfirmation.rejected);
				ASSERT_FALSE(resumedConnection.turnConfirmation.rejected);
				ASSERT_FALSE(playingConcurrentPlayer.turnConfirmation.rejected);
			}
			else
			{
				ASSERT_NO_FATAL_FAILURE(verifyGameplayChat(1));
			}

			std::string mapFilename = std::filesystem::path(mapResource).filename().string();
			std::transform(mapFilename.begin(), mapFilename.end(), mapFilename.begin(),
				[](unsigned char c){ return static_cast<char>(std::tolower(c)); });
			const bool generatedThreeHumanMap = mapFilename == "lanthreehumanstartmap.h3m";

			// Finish a complete human round through three independent connections.
			// Player turns may become available sequentially or simultaneously.
			std::set<PlayerColor> endedPlayers;
			std::set<PlayerColor> guestsWithHeroMove;
			std::map<PlayerColor, std::pair<ObjectInstanceID, int3>> pendingGuestMoves;
			const auto submitGuestMove = [&](auto & guest, PlayerColor color)
			{
				ASSERT_NE(guest.activeGameState, nullptr);
				const CGHeroInstance * selectedHero = nullptr;
				for(int heroIndex = 0; heroIndex < 3; ++heroIndex)
				{
					const auto * candidate = guest.activeGameState->getMap().getHero(HeroTypeID(heroIndex));
					if(candidate && candidate->getOwner() == color)
						selectedHero = candidate;
				}
				ASSERT_NE(selectedHero, nullptr);
				const auto origin = selectedHero->anchorPos();
				const int3 destination(origin.x + 1, origin.y, origin.z);
				guest.heroMoveResults.erase(2);
				for(auto * destinations : {&host.successfulHeroDestinations,
					&resumedConnection.successfulHeroDestinations, &playingConcurrentPlayer.successfulHeroDestinations})
					destinations->erase(selectedHero->id);
				ASSERT_TRUE(pendingGuestMoves.emplace(color, std::make_pair(selectedHero->id, destination)).second);
				MoveHero move({destination}, EPathfindingLayer::LAND, selectedHero->id, false);
				move.player = color;
				move.requestID = 2;
				guest.peer->sendPack(move);
			};
			if(generatedThreeHumanMap && simultaneousTimedMatch)
			{
				// Queue both guest moves before pumping either connection or ending a turn.
				submitGuestMove(resumedConnection, *resumedConnection.ownedGameplayColor);
				submitGuestMove(playingConcurrentPlayer, *playingConcurrentPlayer.ownedGameplayColor);
				ASSERT_EQ(pendingGuestMoves.size(), 2U);
			}
			for(std::size_t turnIndex = 0; turnIndex < players.size(); ++turnIndex)
			{
				network->getContext().restart();
				const auto availableDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				auto activeClient = players.end();
				while(std::chrono::steady_clock::now() < availableDeadline)
				{
					activeClient = std::find_if(players.begin(), players.end(), [&](const ActiveTurnClient & client)
					{
						return client.ownColor && !endedPlayers.contains(*client.ownColor)
							&& client.startedTurns->contains(*client.ownColor)
							&& (!simultaneousTimedMatch || client.peer != host.peer.get()
								|| endedPlayers.size() == players.size() - 1);
					});
					if(activeClient != players.end())
						break;
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				}
				ASSERT_NE(activeClient, players.end())
					<< "Production server never granted a gameplay turn to the remaining LAN player";
				ASSERT_FALSE(activeClient->appliedResult->has_value());
				// Exercise both guests, including the cache-backed guest in the repeat
				// match. A successful turn alone does not prove that the loaded mod
				// set supports gameplay requests and their broadcast to other peers.
				if(generatedThreeHumanMap && activeClient->peer != host.peer.get())
				{
					auto & movingGuest = activeClient->peer == resumedConnection.peer.get()
						? resumedConnection : playingConcurrentPlayer;
					const auto color = *activeClient->ownColor;
					if(!simultaneousTimedMatch)
						submitGuestMove(movingGuest, color);
					ASSERT_TRUE(pendingGuestMoves.contains(color));
					const auto & [heroId, destination] = pendingGuestMoves.at(color);
					const auto allPeersReceivedMove = [&]()
					{
						return host.successfulHeroDestinations.contains(heroId)
							&& resumedConnection.successfulHeroDestinations.contains(heroId)
							&& playingConcurrentPlayer.successfulHeroDestinations.contains(heroId);
					};
					network->getContext().restart();
					const auto moveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
					while((!movingGuest.heroMoveResults.contains(2) || !allPeersReceivedMove())
						&& std::chrono::steady_clock::now() < moveDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(movingGuest.heroMoveResults.contains(2));
					ASSERT_TRUE(movingGuest.heroMoveResults.at(2))
						<< "Production server did not accept the guest's hero move";
					ASSERT_TRUE(allPeersReceivedMove())
						<< "A LAN peer missed the successful move for this hero";
					ASSERT_EQ(host.successfulHeroDestinations.at(heroId), destination);
					ASSERT_EQ(resumedConnection.successfulHeroDestinations.at(heroId), destination);
					ASSERT_EQ(playingConcurrentPlayer.successfulHeroDestinations.at(heroId), destination);
					if(simultaneousTimedMatch)
						ASSERT_FALSE(host.completedGameplayTurns.contains(*host.ownedGameplayColor))
							<< "Both guests must be able to move before the host ends its turn";
					guestsWithHeroMove.insert(color);
				}
				if(generatedThreeHumanMap && simultaneousTimedMatch && activeClient->peer == host.peer.get())
				{
					ASSERT_EQ(endedPlayers.size(), 2U);
					ASSERT_TRUE(endedPlayers.contains(*resumedConnection.ownedGameplayColor));
					ASSERT_TRUE(endedPlayers.contains(*playingConcurrentPlayer.ownedGameplayColor));
					ASSERT_NE(host.activeGameState, nullptr);
					const CGHeroInstance * hero = nullptr;
					for(int index = 0; index < 3; ++index)
					{
						const auto * candidate = host.activeGameState->getMap().getHero(HeroTypeID(index));
						if(candidate && candidate->getOwner() == *host.ownedGameplayColor)
							hero = candidate;
					}
					ASSERT_NE(hero, nullptr);
					const auto heroId = hero->id;
					const auto origin = hero->anchorPos();
					const int3 destination(origin.x + 1, origin.y, origin.z);
					const auto verifyHostMove = [&](const int3 & target, int requestID)
					{
						host.heroMoveResults.erase(requestID);
						for(auto * destinations : {&host.successfulHeroDestinations,
							&resumedConnection.successfulHeroDestinations, &playingConcurrentPlayer.successfulHeroDestinations})
							destinations->erase(heroId);
						MoveHero move({target}, EPathfindingLayer::LAND, heroId, false);
						move.player = *host.ownedGameplayColor;
						move.requestID = requestID;
						host.peer->sendPack(move);
						const auto allReceived = [&]()
						{
							return host.successfulHeroDestinations.contains(heroId)
								&& resumedConnection.successfulHeroDestinations.contains(heroId)
								&& playingConcurrentPlayer.successfulHeroDestinations.contains(heroId);
						};
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
						network->getContext().restart();
						while((!host.heroMoveResults.contains(requestID) || !allReceived())
							&& std::chrono::steady_clock::now() < deadline)
							network->getContext().run_one_for(std::chrono::milliseconds(50));
						ASSERT_TRUE(host.heroMoveResults.contains(requestID));
						ASSERT_TRUE(host.heroMoveResults.at(requestID));
						ASSERT_TRUE(allReceived()) << "Both guests must receive host movement after ending their turns";
						ASSERT_EQ(host.successfulHeroDestinations.at(heroId), target);
						ASSERT_EQ(resumedConnection.successfulHeroDestinations.at(heroId), target);
						ASSERT_EQ(playingConcurrentPlayer.successfulHeroDestinations.at(heroId), target);
						ASSERT_FALSE(host.observedGameplayDays.contains(2U));
					};
					ASSERT_NO_FATAL_FAILURE(verifyHostMove(destination, 5));
					ASSERT_NO_FATAL_FAILURE(verifyHostMove(origin, 6));
					RecordProperty(windowsTimedMatch ? "windowsTimedHostMovesAfterGuestTurns"
						: "linuxCacheHostMovesAfterGuestTurns", "passed");
				}
				// Leave the prepared guest's second turn unconfirmed in the Windows loss match.
				if(windowsTimedMatch && interruptActiveMatch && activeClient->peer == host.peer.get())
					resumedConnection.turnConfirmation.deferred = true;
				EndTurn finishTurn;
				finishTurn.player = *activeClient->ownColor;
				finishTurn.requestID = 1;
				activeClient->peer->sendPack(finishTurn);
				network->getContext().restart();
				const auto endTurnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				while(!activeClient->appliedResult->has_value() && std::chrono::steady_clock::now() < endTurnDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(activeClient->appliedResult->has_value())
					<< "Production server did not acknowledge a registered player's end-turn request";
				ASSERT_TRUE(activeClient->appliedResult->value())
					<< "Production server rejected a registered player's end-turn request";

				network->getContext().restart();
				const auto turnBroadcastDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				while((!host.completedGameplayTurns.contains(finishTurn.player)
					|| !resumedConnection.completedGameplayTurns.contains(finishTurn.player)
					|| !playingConcurrentPlayer.completedGameplayTurns.contains(finishTurn.player))
					&& std::chrono::steady_clock::now() < turnBroadcastDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(host.completedGameplayTurns.contains(finishTurn.player))
					<< "Production server did not broadcast a completed turn to the host";
				ASSERT_TRUE(resumedConnection.completedGameplayTurns.contains(finishTurn.player))
					<< "Prepared LAN guest missed a completed turn";
				ASSERT_TRUE(playingConcurrentPlayer.completedGameplayTurns.contains(finishTurn.player))
					<< "Second LAN guest missed a completed turn";
				endedPlayers.insert(finishTurn.player);
				if(simultaneousTimedMatch && finishTurn.player != *host.ownedGameplayColor)
				{
					// The host remains in its first turn while each guest finishes.
					const auto hostColor = *host.ownedGameplayColor;
					const std::array<const std::map<PlayerColor, TurnTimerInfo> *, 3> peerTimers{{
						&host.observedTurnTimers, &resumedConnection.observedTurnTimers,
						&playingConcurrentPlayer.observedTurnTimers
					}};
					std::array<int, 3> hostTimes{};
					std::array<int, 3> guestTimes{};
					for(std::size_t i = 0; i < peerTimers.size(); ++i)
					{
						const auto & timers = *peerTimers[i];
						ASSERT_TRUE(timers.contains(finishTurn.player));
						ASSERT_TRUE(timers.contains(hostColor));
						ASSERT_TRUE(timers.at(finishTurn.player).isTurnEnded);
						ASSERT_FALSE(timers.at(hostColor).isTurnEnded);
						guestTimes[i] = timers.at(finishTurn.player).turnTimer;
						hostTimes[i] = timers.at(hostColor).turnTimer;
					}
					const auto hostContinuesCounting = [&]()
					{
						for(std::size_t i = 0; i < peerTimers.size(); ++i)
							if(peerTimers[i]->at(hostColor).turnTimer >= hostTimes[i])
								return false;
						return true;
					};
					const auto countdownDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
					network->getContext().restart();
					while(!hostContinuesCounting() && std::chrono::steady_clock::now() < countdownDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(hostContinuesCounting())
						<< "The host clock must keep counting after a guest ends its turn";
					for(std::size_t i = 0; i < peerTimers.size(); ++i)
					{
						const auto & endedTimer = peerTimers[i]->at(finishTurn.player);
						ASSERT_TRUE(endedTimer.isTurnEnded);
						ASSERT_EQ(endedTimer.turnTimer, guestTimes[i])
							<< "A completed guest turn must not consume time while the host is still playing";
					}
				}
			}
			if(generatedThreeHumanMap)
			{
				ASSERT_EQ(guestsWithHeroMove.size(), 2U);
				ASSERT_TRUE(guestsWithHeroMove.contains(*resumedConnection.ownedGameplayColor));
				ASSERT_TRUE(guestsWithHeroMove.contains(*playingConcurrentPlayer.ownedGameplayColor));
			}
			EXPECT_EQ(endedPlayers, ownedPlayers)
				<< "Not every human player completed their first gameplay turn";

			// Acknowledgements alone do not advance the calendar. All three peers
			// must receive day two from the independent production server.
			network->getContext().restart();
			const auto nextDayDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
			while((!host.observedGameplayDays.contains(2U)
				|| !resumedConnection.observedGameplayDays.contains(2U)
				|| !playingConcurrentPlayer.observedGameplayDays.contains(2U))
				&& std::chrono::steady_clock::now() < nextDayDeadline)
				network->getContext().run_one_for(std::chrono::milliseconds(50));
			EXPECT_TRUE(host.observedGameplayDays.contains(2U))
				<< "Host never received the new-day packet after the complete LAN round";
			EXPECT_TRUE(resumedConnection.observedGameplayDays.contains(2U))
				<< "Prepared LAN guest did not advance to the second day";
			EXPECT_TRUE(playingConcurrentPlayer.observedGameplayDays.contains(2U))
				<< "Second LAN guest did not advance to the second day";

			if(generatedThreeHumanMap)
			{
				// Complete a real victory objective only after all players have played.
				ASSERT_TRUE(host.observedGameplayDays.contains(2U));
				ASSERT_TRUE(host.ownedGameplayColor.has_value());
				ASSERT_TRUE(host.gameplayOutcomes.empty());
				const auto winner = *host.ownedGameplayColor;
				const auto secondHostTurn = [&]()
				{
					const auto found = host.gameplayTurnStarts.find(winner);
					return found != host.gameplayTurnStarts.end() && found->second >= 2;
				};
				network->getContext().restart();
				const auto secondTurnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
				while(!secondHostTurn() && std::chrono::steady_clock::now() < secondTurnDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(secondHostTurn()) << "Host never received its second gameplay turn";
				if(windowsTimedMatch && interruptActiveMatch)
				{
					const auto waitingColor = *resumedConnection.ownedGameplayColor;
					const auto hostColor = *host.ownedGameplayColor;
					const auto pendingTurnObserved = [&]()
					{
						if(!resumedConnection.turnConfirmation.pending.has_value()
							|| resumedConnection.turnConfirmation.accepted.size() != 1
							|| host.turnConfirmation.accepted.size() != 2
							|| playingConcurrentPlayer.turnConfirmation.accepted.size() != 2)
							return false;
						for(const auto * timers : {&host.observedTurnTimers,
							&resumedConnection.observedTurnTimers, &playingConcurrentPlayer.observedTurnTimers})
						{
							const auto waiting = timers->find(waitingColor);
							const auto running = timers->find(hostColor);
							if(waiting == timers->end() || running == timers->end())
								return false;
							if(waiting->second.isActive || waiting->second.isTurnEnded
								|| waiting->second.isBattle || waiting->second.turnTimer != 300000)
								return false;
							if(!running->second.isActive || running->second.isTurnEnded
								|| running->second.isBattle || running->second.turnTimer <= 0
								|| running->second.turnTimer >= 300000)
								return false;
						}
						return true;
					};
					const auto confirmationDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
					network->getContext().restart();
					while(!pendingTurnObserved() && std::chrono::steady_clock::now() < confirmationDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(pendingTurnObserved())
						<< "Prepared guest must still be awaiting day-two confirmation when the host is lost";
					ASSERT_FALSE(host.turnConfirmation.rejected);
					ASSERT_FALSE(resumedConnection.turnConfirmation.rejected);
					ASSERT_FALSE(playingConcurrentPlayer.turnConfirmation.rejected);
				}
				else if(simultaneousTimedMatch)
				{
					const auto allConfirmedAgain = [&]()
					{
						return host.turnConfirmation.accepted.size() == 2
							&& resumedConnection.turnConfirmation.accepted.size() == 2
							&& playingConcurrentPlayer.turnConfirmation.accepted.size() == 2;
					};
					const auto confirmationDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
					network->getContext().restart();
					while(!allConfirmedAgain() && std::chrono::steady_clock::now() < confirmationDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(allConfirmedAgain()) << "All LAN players must confirm fresh timed turns on day two";
					ASSERT_FALSE(host.turnConfirmation.rejected);
					ASSERT_FALSE(resumedConnection.turnConfirmation.rejected);
					ASSERT_FALSE(playingConcurrentPlayer.turnConfirmation.rejected);
					RecordProperty(windowsTimedMatch ? "windowsTimedTurnConfirmations"
						: "linuxCacheTimedTurnConfirmations", "passed");
				}
				ASSERT_TRUE(resumedConnection.observedGameplayDays.contains(2U));
				ASSERT_TRUE(playingConcurrentPlayer.observedGameplayDays.contains(2U));
				ASSERT_NO_FATAL_FAILURE(verifyGameplayChat(2));
				if(windowsTimedMatch && interruptActiveMatch)
				{
					ASSERT_TRUE(resumedConnection.turnConfirmation.pending.has_value())
						<< "Day-two chat must not confirm the prepared guest's pending turn";
					ASSERT_EQ(resumedConnection.turnConfirmation.accepted.size(), 1U);
					RecordProperty("gameplayChatWhileDayTwoConfirmationPending", "passed");
				}
				if(interruptActiveMatch)
				{
					ASSERT_TRUE(resumedConnection.gameplayOutcomes.empty());
					ASSERT_TRUE(playingConcurrentPlayer.gameplayOutcomes.empty());
				}
				else
				{
					const CGHeroInstance * hero = nullptr;
					ASSERT_NE(host.activeGameState, nullptr);
					for(int index = 0; index < 3; ++index)
					{
						const auto * candidate = host.activeGameState->getMap().getHero(HeroTypeID(index));
						if(candidate && candidate->getOwner() == winner)
							hero = candidate;
					}
					ASSERT_NE(hero, nullptr);
					const auto origin = hero->anchorPos();
					std::optional<int3> objective;
					for(const auto & object : host.activeGameState->getMap().getObjects())
					{
						if(!object || object->ID != Obj::RESOURCE)
							continue;
						const auto target = hero->convertFromVisitablePos(object->visitablePos());
						if(target.z == origin.z && std::abs(target.x - origin.x) <= 1
							&& std::abs(target.y - origin.y) <= 1 && target != origin)
						{
							ASSERT_FALSE(objective.has_value());
							objective = target;
						}
					}
					ASSERT_TRUE(objective.has_value()) << "The LAN map has no reachable victory resource";
					MoveHero collect({*objective}, EPathfindingLayer::LAND, hero->id, false);
					collect.player = winner;
					collect.requestID = 3;
					host.peer->sendPack(collect);
					std::map<PlayerColor, bool> expectedOutcomes;
					for(const auto color : ownedPlayers)
						expectedOutcomes.emplace(color, color == winner);
					network->getContext().restart();
					const auto victoryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
					while((host.gameplayOutcomes.size() < expectedOutcomes.size()
						|| resumedConnection.gameplayOutcomes.size() < expectedOutcomes.size()
						|| playingConcurrentPlayer.gameplayOutcomes.size() < expectedOutcomes.size())
						&& std::chrono::steady_clock::now() < victoryDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					EXPECT_EQ(host.gameplayOutcomes, expectedOutcomes) << "Host did not receive the complete match result";
					EXPECT_EQ(resumedConnection.gameplayOutcomes, expectedOutcomes)
						<< "Prepared guest did not receive the authoritative victory/defeat results";
					EXPECT_EQ(playingConcurrentPlayer.gameplayOutcomes, expectedOutcomes)
						<< "Second guest did not receive the authoritative victory/defeat results";
				}
			}

			const std::set<std::string> expectedHumans = {
				"LAN integration host", "LAN integration guest", "LAN concurrent guest"};
			// HostClient and JoinGuest are different types, but both expose the
			// same set of human player names received from LobbyStartGame.
			for(const auto * playerNames : {&host.initializedHumanPlayers,
				&resumedConnection.initializedHumanPlayers, &playingConcurrentPlayer.initializedHumanPlayers})
			{
				for(const auto & name : expectedHumans)
					EXPECT_TRUE(playerNames->contains(name))
						<< "Initialized multiplayer game did not assign a human slot to " << name;
			}
			bool lostHostAfterMatch = false;
#if defined(__linux__) && !defined(VCMI_MOBILE)
			// The cache-match CI owns a second independent server in its own
			// network namespace. Normally drop it after authoritative results;
			// the interruption fixture instead stops it during day two, before victory.
			// Wait for both real TCP disconnect callbacks before restoration.
			if(const char * fixtureHostPid = std::getenv("VCMI_LAN_TEST_CACHE_MATCH_HOST_PID"))
			{
				ASSERT_TRUE(cacheMatchRequested);
				ASSERT_TRUE(generatedThreeHumanMap);
				ASSERT_FALSE(playingConcurrentPlayer.disconnected);
				ASSERT_FALSE(resumedConnection.disconnected);
				const auto pid = static_cast<pid_t>(std::stol(fixtureHostPid));
				ASSERT_GT(pid, 1);
				bool stoppedHost = false;
				const auto terminateStoppedHost = vstd::makeScopeGuard([&]()
				{
					if(stoppedHost)
						::kill(pid, SIGKILL);
				});
				if(silentActiveMatch)
				{
					// Keep the real server and its sockets alive while the application
					// stops answering. This exercises the receive watchdog, not EOF.
					// Shorten the production three-minute deadline for the fixture;
					// the real ten-second heartbeat scheduling remains unchanged.
					playingConcurrentPlayer.connection->setReceiveTimeout(std::chrono::seconds(12));
					resumedConnection.connection->setReceiveTimeout(std::chrono::seconds(12));
					ASSERT_EQ(::kill(pid, SIGSTOP), 0);
					stoppedHost = true;
				}
				else
					ASSERT_EQ(::kill(pid, SIGKILL), 0);
				network->getContext().restart();
				const auto lossDeadline = std::chrono::steady_clock::now()
					+ std::chrono::seconds(silentActiveMatch ? 35 : 15);
				while((!playingConcurrentPlayer.disconnected || !resumedConnection.disconnected)
					&& std::chrono::steady_clock::now() < lossDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(playingConcurrentPlayer.disconnected) << "Cache-backed guest missed real host transport loss";
				ASSERT_TRUE(resumedConnection.disconnected) << "Installed-only guest missed real host transport loss";
				if(silentActiveMatch)
				{
					// Both callbacks must precede termination. Only then allow
					// the CI driver to launch the replacement host.
					ASSERT_EQ(::kill(pid, 0), 0);
					ASSERT_EQ(::kill(pid, SIGKILL), 0);
					stoppedHost = false;
					RecordProperty("linuxSilentActiveHostWatchdogBothGuests", "passed");
				}
				lostHostAfterMatch = true;
			}
#elif defined(_WIN32) && !defined(VCMI_MOBILE)
			// The Windows validation driver supplies only its independent server PID.
			if(const char * fixtureHostPid = std::getenv("VCMI_LAN_TEST_WINDOWS_MATCH_HOST_PID"))
			{
				ASSERT_TRUE(generatedThreeHumanMap);
				ASSERT_FALSE(playingConcurrentPlayer.disconnected);
				ASSERT_FALSE(resumedConnection.disconnected);
				const auto pid = std::stoul(fixtureHostPid);
				ASSERT_GT(pid, 1UL);
				const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
				ASSERT_NE(process, nullptr) << "OpenProcess failed: " << GetLastError();
				const auto closeProcess = vstd::makeScopeGuard([&]() { CloseHandle(process); });
				ASSERT_EQ(WaitForSingleObject(process, 0), WAIT_TIMEOUT);
				ASSERT_TRUE(TerminateProcess(process, 1)) << "TerminateProcess failed: " << GetLastError();
				ASSERT_EQ(WaitForSingleObject(process, 15000), WAIT_OBJECT_0);
				network->getContext().restart();
				const auto lossDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
				while((!playingConcurrentPlayer.disconnected || !resumedConnection.disconnected)
					&& std::chrono::steady_clock::now() < lossDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(50));
				ASSERT_TRUE(playingConcurrentPlayer.disconnected) << "Windows guest missed real host transport loss";
				ASSERT_TRUE(resumedConnection.disconnected) << "Prepared Windows guest missed real host transport loss";
				lostHostAfterMatch = true;
			}
#endif
			if(!lostHostAfterMatch)
			{
				playingConcurrentPlayer.connection->close();
				resumedConnection.connection->close();
			}
			relaunchedGuest.restoreLanSession();
			ModsPresetState restoredGuest(true);
			EXPECT_EQ(restoredGuest.getActivePreset(), personalName);
			EXPECT_EQ(restoredGuest.exportCurrentPreset().toCompactString(), personalPreset);
			EXPECT_EQ(restoredGuest.getAllPresets(), personalPresets);
			EXPECT_EQ(restoredGuest.getActiveMods(), personalMods);
			if(installedJoinPayload)
				EXPECT_EQ(hostPayloadBytes(), *installedJoinPayload + intentionalArchivePayload)
					<< "Installed-only guest retransmitted archive bytes during the completed match";
			if(cacheMatchRequested)
			{
				ASSERT_TRUE(generatedThreeHumanMap);
				ASSERT_EQ(playingGuest, &rejoinedPlayer);
				ASSERT_TRUE(installedJoinPayload.has_value());
				ASSERT_EQ(hostPayloadBytes(), *installedJoinPayload + intentionalArchivePayload);
				if(mixedMatchRequested)
				{
					ASSERT_TRUE(lostHostAfterMatch);
					ASSERT_TRUE(recoverMixedMatch);
					ASSERT_NO_FATAL_FAILURE(recoverMixedMatch());
				}
				for(const auto & root : {std::string(requiredMod), std::string(secondMod)})
				{
					if(mixedMatchRequested && root == requiredMod)
					{
						ASSERT_TRUE(std::filesystem::is_regular_file(recoveredCacheMatchData / "Mods" / root / "mod.json"));
						ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(recoveredCacheMatchData, root, syncedMods->archives.at(root).sha256));
					}
					else
					{
						ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(recoveredCacheMatchData, root, syncedMods->archives.at(root).sha256));
						ASSERT_FALSE(std::filesystem::exists(recoveredCacheMatchData / "Mods" / root));
					}
				}
#if defined(__linux__) && !defined(VCMI_MOBILE)
				if(interruptActiveMatch)
				{
					// The CI driver starts a new server in the same LAN namespace
					// only after the interrupted server has exited.
					const char * ready = std::getenv("VCMI_LAN_TEST_REPLACEMENT_READY");
					const char * replacementPortValue = std::getenv("VCMI_LAN_TEST_REPLACEMENT_PORT");
					const char * replacementLogPath = std::getenv("VCMI_LAN_TEST_REPLACEMENT_LOG");
					ASSERT_NE(ready, nullptr);
					ASSERT_NE(replacementPortValue, nullptr);
					ASSERT_NE(replacementLogPath, nullptr);
					const auto replacementPortNumber = std::stoul(replacementPortValue);
					ASSERT_GT(replacementPortNumber, 0U);
					ASSERT_LE(replacementPortNumber, 65535U);
					const auto replacementPort = static_cast<std::uint16_t>(replacementPortNumber);
					const auto readinessDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
					while(!std::filesystem::is_regular_file(ready) && std::chrono::steady_clock::now() < readinessDeadline)
						std::this_thread::sleep_for(std::chrono::milliseconds(200));
					ASSERT_TRUE(std::filesystem::is_regular_file(ready));

					const auto retained = LanModArchiveCache::findVerifiedArchive(recoveredCacheMatchData,
						secondMod, syncedMods->archives.at(secondMod).sha256);
					ASSERT_TRUE(retained);
					const auto writeTime = std::filesystem::last_write_time(*retained);
					const auto fingerprint = recoveredCacheMatchTarget->approvedHostModsSha256;
					HostClient replacementHost;
					PreviewGuest replacementPreview(true);
					JoinGuest replacementInstalled;
					JoinGuest replacementCached;
					auto replacementNetwork = INetworkHandler::createHandler();
					const auto pump = [&](const auto & condition, int seconds)
					{
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
						while(!condition() && std::chrono::steady_clock::now() < deadline)
						{
							replacementNetwork->getContext().restart();
							replacementNetwork->getContext().run_for(std::chrono::milliseconds(100));
						}
						return condition();
					};
					replacementNetwork->connectToRemote(replacementHost, hostAddress, replacementPort);
					ASSERT_TRUE(pump([&](){ return replacementHost.joined; }, 15)) << replacementHost.error;
					replacementNetwork->connectToRemote(replacementPreview, hostAddress, replacementPort);
					ASSERT_TRUE(pump([&](){ return replacementPreview.response != nullptr; }, 15)) << replacementPreview.error;
					const auto * offer = dynamic_cast<LobbyModSyncPreview *>(replacementPreview.response.get());
					ASSERT_NE(offer, nullptr);
					ASSERT_TRUE(offer->acceptingPlayers);
					ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(offer->mods, offer->archives), fingerprint);
					ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(recoveredCacheMatchData, fingerprint));
					const ModListVerificationStatus mixedStatuses{
						{requiredMod, ModVerificationStatus::DISABLED},
						{secondMod, ModVerificationStatus::NOT_INSTALLED},
						{"lan-ci-extra.units", ModVerificationStatus::NOT_INSTALLED}
					};
					const auto availability = ModVerificationInfo::inspectHostArchiveAvailability(
						mixedStatuses, offer->archives, recoveredCacheMatchData);
					ASSERT_EQ(availability.at(secondMod), LanArchivePreviewState::VERIFIED_IN_CACHE);
					ASSERT_FALSE(availability.contains(requiredMod));
					ASSERT_EQ(ModVerificationInfo::estimateUncachedArchiveBytes(availability, offer->archives), 0U);
					replacementPreview.connection->close();

					replacementInstalled.uuid = resumedConnection.uuid;
					replacementInstalled.playerName = resumedConnection.playerName;
					replacementCached.uuid = playingConcurrentPlayer.uuid;
					replacementCached.playerName = playingConcurrentPlayer.playerName;
					replacementNetwork->connectToRemote(replacementInstalled, hostAddress, replacementPort);
					ASSERT_TRUE(pump([&](){ return replacementInstalled.joined; }, 15)) << replacementInstalled.error;
					// Reopen the same recovered desktop profile against the new endpoint.
					// Register the match peer using the target persisted by real vcmiclient startup.
					auto replacementTarget = *recoveredCacheMatchTarget;
					replacementTarget.port = replacementPort;
					std::function<void()> recoverReplacement;
					const auto verifyReplacementJoin = [&](const LanRejoinTarget & target)
					{
						ASSERT_EQ(target.hostname, hostAddress);
						ASSERT_EQ(target.port, replacementPort);
						ASSERT_EQ(target.approvedHostModsSha256, fingerprint);
						ASSERT_EQ(target.playerNames, std::vector<std::string>{replacementCached.playerName});
						replacementNetwork->connectToRemote(replacementCached, target.hostname, target.port);
						ASSERT_TRUE(pump([&](){ return replacementCached.joined; }, 15)) << replacementCached.error;
					};
					ASSERT_NO_FATAL_FAILURE(verifyDesktopClientMountAndRecovery(secondMod, recoveredCacheMatchData,
						syncedMods->archives.at(secondMod).sha256, verifyReplacementJoin, {}, replacementTarget,
						&recoverReplacement, &recoveredCacheMatchConfig));
					ASSERT_TRUE(recoverReplacement);
					ASSERT_NE(replacementInstalled.assignedClientId, replacementCached.assignedClientId);
					ASSERT_EQ(replacementInstalled.assignedHostId, replacementHost.peer->connectionID);
					ASSERT_EQ(replacementCached.assignedHostId, replacementHost.peer->connectionID);

					LobbySetMap replacementMap;
					replacementMap.mapInfo = chosenMap;
					replacementHost.peer->sendPack(replacementMap);
					LobbyPrepareStartGame replacementPrepare;
					replacementHost.peer->sendPack(replacementPrepare);
					LobbyStartGame replacementStart;
					replacementHost.peer->sendPack(replacementStart);
					ASSERT_TRUE(pump([&]()
					{
						return replacementHost.receivedInitializedStart && replacementInstalled.receivedInitializedStart
							&& replacementCached.receivedInitializedStart;
					}, 60));
					ASSERT_EQ(replacementHost.initializedHumanPlayers, expectedHumans);
					ASSERT_EQ(replacementInstalled.initializedHumanPlayers, expectedHumans);
					ASSERT_EQ(replacementCached.initializedHumanPlayers, expectedHumans);
					ASSERT_TRUE(replacementHost.ownedGameplayColor.has_value());
					const auto color = *replacementHost.ownedGameplayColor;
					ASSERT_TRUE(pump([&](){ return replacementHost.notifiedGameplayTurns.contains(color); }, 20));
					ASSERT_NE(replacementHost.activeGameState, nullptr);
					const CGHeroInstance * hero = nullptr;
					for(int index = 0; index < 3; ++index)
					{
						const auto * candidate = replacementHost.activeGameState->getMap().getHero(HeroTypeID(index));
						if(candidate && candidate->getOwner() == color)
							hero = candidate;
					}
					ASSERT_NE(hero, nullptr);
					const auto origin = hero->anchorPos();
					const int3 destination(origin.x + 1, origin.y, origin.z);
					MoveHero move({destination}, EPathfindingLayer::LAND, hero->id, false);
					move.player = color;
					move.requestID = 2;
					replacementHost.peer->sendPack(move);
					ASSERT_TRUE(pump([&]()
					{
						return replacementHost.heroMoveResults.contains(move.requestID)
							&& replacementHost.lastSuccessfulHeroDestination.has_value()
							&& replacementInstalled.lastSuccessfulHeroDestination.has_value()
							&& replacementCached.lastSuccessfulHeroDestination.has_value();
					}, 20));
					ASSERT_TRUE(replacementHost.heroMoveResults.at(move.requestID));
					ASSERT_EQ(*replacementHost.lastSuccessfulHeroDestination, destination);
					ASSERT_EQ(*replacementInstalled.lastSuccessfulHeroDestination, destination);
					ASSERT_EQ(*replacementCached.lastSuccessfulHeroDestination, destination);


					// Complete the replacement match through all three independent connections.
					const std::array<ActiveTurnClient, 3> replacementPlayers{{
						{replacementHost.peer.get(), replacementHost.ownedGameplayColor,
							&replacementHost.notifiedGameplayTurns, &replacementHost.endTurnAccepted},
						{replacementInstalled.peer.get(), replacementInstalled.ownedGameplayColor,
							&replacementInstalled.notifiedGameplayTurns, &replacementInstalled.endTurnAccepted},
						{replacementCached.peer.get(), replacementCached.ownedGameplayColor,
							&replacementCached.notifiedGameplayTurns, &replacementCached.endTurnAccepted}
					}};
					std::set<PlayerColor> replacementColors;
					for(const auto & player : replacementPlayers)
					{
						ASSERT_TRUE(player.ownColor.has_value());
						replacementColors.insert(*player.ownColor);
					}
					ASSERT_EQ(replacementColors.size(), replacementPlayers.size());
					const auto verifyMove = [&](auto & player, ObjectInstanceID heroId, const int3 & target, int requestId)
					{
						player.heroMoveResults.erase(requestId);
						for(auto * positions : {&replacementHost.successfulHeroDestinations,
							&replacementInstalled.successfulHeroDestinations, &replacementCached.successfulHeroDestinations})
							positions->erase(heroId);
						MoveHero request({target}, EPathfindingLayer::LAND, heroId, false);
						request.player = *player.ownedGameplayColor;
						request.requestID = requestId;
						player.peer->sendPack(request);
						ASSERT_TRUE(pump([&]()
						{
							return player.heroMoveResults.contains(request.requestID)
								&& replacementHost.successfulHeroDestinations.contains(heroId)
								&& replacementInstalled.successfulHeroDestinations.contains(heroId)
								&& replacementCached.successfulHeroDestinations.contains(heroId);
						}, 20));
						ASSERT_TRUE(player.heroMoveResults.at(request.requestID));
						EXPECT_EQ(replacementHost.successfulHeroDestinations.at(heroId), target);
						EXPECT_EQ(replacementInstalled.successfulHeroDestinations.at(heroId), target);
						EXPECT_EQ(replacementCached.successfulHeroDestinations.at(heroId), target);
					};
					const auto moveGuest = [&](auto & guest)
					{
						ASSERT_NE(guest.activeGameState, nullptr);
						const CGHeroInstance * guestHero = nullptr;
						for(int index = 0; index < 3; ++index)
						{
							const auto * candidate = guest.activeGameState->getMap().getHero(HeroTypeID(index));
							if(candidate && candidate->getOwner() == *guest.ownedGameplayColor)
								guestHero = candidate;
						}
						ASSERT_NE(guestHero, nullptr);
						const auto position = guestHero->anchorPos();
						ASSERT_NO_FATAL_FAILURE(verifyMove(guest, guestHero->id,
							int3(position.x + 1, position.y, position.z), 2));
					};
					std::set<PlayerColor> finishedReplacementTurns;
					for(std::size_t turn = 0; turn < replacementPlayers.size(); ++turn)
					{
						auto active = replacementPlayers.end();
						ASSERT_TRUE(pump([&]()
						{
							active = std::find_if(replacementPlayers.begin(), replacementPlayers.end(), [&](const ActiveTurnClient & player)
							{
								return !finishedReplacementTurns.contains(*player.ownColor)
									&& player.startedTurns->contains(*player.ownColor);
							});
							return active != replacementPlayers.end();
						}, 20));
						if(active->peer == replacementInstalled.peer.get())
							ASSERT_NO_FATAL_FAILURE(moveGuest(replacementInstalled));
						else if(active->peer == replacementCached.peer.get())
							ASSERT_NO_FATAL_FAILURE(moveGuest(replacementCached));
						ASSERT_FALSE(active->appliedResult->has_value());
						EndTurn end;
						end.player = *active->ownColor;
						end.requestID = 1;
						active->peer->sendPack(end);
						ASSERT_TRUE(pump([&]()
						{
							return active->appliedResult->has_value()
								&& replacementHost.completedGameplayTurns.contains(end.player)
								&& replacementInstalled.completedGameplayTurns.contains(end.player)
								&& replacementCached.completedGameplayTurns.contains(end.player);
						}, 20));
						ASSERT_TRUE(active->appliedResult->value());
						finishedReplacementTurns.insert(end.player);
					}
					ASSERT_EQ(finishedReplacementTurns, replacementColors);
					ASSERT_TRUE(pump([&]()
					{
						const auto starts = replacementHost.gameplayTurnStarts.find(color);
						return replacementHost.observedGameplayDays.contains(2U)
							&& replacementInstalled.observedGameplayDays.contains(2U)
							&& replacementCached.observedGameplayDays.contains(2U)
							&& starts != replacementHost.gameplayTurnStarts.end() && starts->second >= 2;
					}, 20));
					ASSERT_TRUE(replacementHost.gameplayOutcomes.empty());
					ASSERT_TRUE(replacementInstalled.gameplayOutcomes.empty());
					ASSERT_TRUE(replacementCached.gameplayOutcomes.empty());

					ASSERT_NO_FATAL_FAILURE(verifyMove(replacementHost, hero->id, origin, 3));
					std::optional<int3> objective;
					for(const auto & object : replacementHost.activeGameState->getMap().getObjects())
					{
						if(!object || object->ID != Obj::RESOURCE)
							continue;
						const auto target = hero->convertFromVisitablePos(object->visitablePos());
						if(target.z == origin.z && std::abs(target.x - origin.x) <= 1
							&& std::abs(target.y - origin.y) <= 1 && target != origin)
						{
							ASSERT_FALSE(objective.has_value());
							objective = target;
						}
					}
					ASSERT_TRUE(objective.has_value()) << "Replacement match has no reachable victory resource";
					MoveHero collect({*objective}, EPathfindingLayer::LAND, hero->id, false);
					collect.player = color;
					collect.requestID = 4;
					replacementHost.peer->sendPack(collect);
					std::map<PlayerColor, bool> expectedReplacementOutcomes;
					for(const auto playerColor : replacementColors)
						expectedReplacementOutcomes.emplace(playerColor, playerColor == color);
					ASSERT_TRUE(pump([&]()
					{
						return replacementHost.gameplayOutcomes == expectedReplacementOutcomes
							&& replacementInstalled.gameplayOutcomes == expectedReplacementOutcomes
							&& replacementCached.gameplayOutcomes == expectedReplacementOutcomes;
					}, 30)) << "All replacement match peers must receive authoritative victory and defeat";

					std::ifstream replacementLog(replacementLogPath);
					ASSERT_TRUE(replacementLog.is_open());
					const std::string telemetry((std::istreambuf_iterator<char>(replacementLog)),
						std::istreambuf_iterator<char>());
					ASSERT_NE(telemetry.find("LAN archive offer: root=" + std::string(secondMod)
						+ " sha256=" + syncedMods->archives.at(secondMod).sha256), std::string::npos);
					ASSERT_EQ(telemetry.find("LAN archive payload:"), std::string::npos);
					ASSERT_EQ(LanModArchiveCache::findVerifiedArchive(recoveredCacheMatchData,
						secondMod, syncedMods->archives.at(secondMod).sha256), retained);
					ASSERT_EQ(std::filesystem::last_write_time(*retained), writeTime);
					replacementInstalled.connection->close();
					replacementCached.connection->close();
					replacementHost.connection->close();
					replacementNetwork->getContext().restart();
					replacementNetwork->getContext().run_for(std::chrono::milliseconds(250));
					replacementNetwork->stop();
					ASSERT_NO_FATAL_FAILURE(recoverReplacement());
					ASSERT_EQ(std::filesystem::last_write_time(*retained), writeTime);
					RecordProperty("linuxHostLossReplacementDesktopProfileRecovered", "passed");
					RecordProperty("linuxHostLossReplacementGameplayZeroPayload", "passed");
					RecordProperty("linuxHostLossReplacementCompleteMatch", "passed");
					if(silentActiveMatch)
						RecordProperty("linuxSilentActiveHostReplacementZeroPayload", "passed");
				}
#endif
				if(!HasFailure())
				{
					if(interruptActiveMatch)
					{
						ASSERT_TRUE(lostHostAfterMatch);
						RecordProperty("linuxMixedInstalledCachedInterruptedMatchZeroPayload", "passed");
						RecordProperty("linuxCacheMatchHostLossDuringTurn", "passed");
					}
					else
					{
						RecordProperty(mixedMatchRequested ? "linuxMixedInstalledCachedCompleteMatchZeroPayload"
							: "linuxRecoveredCacheCompleteMatchZeroPayload", "passed");
						if(simultaneousTimedMatch)
							RecordProperty("linuxCacheSimultaneousTurns", "passed");
						if(lostHostAfterMatch)
							RecordProperty("linuxCacheMatchHostLossAfterResult", "passed");
					}
				}
			}
			if(generatedThreeHumanMap && !HasFailure())
			{
				RecordProperty("bothLanGuestsMovedHeroes", "passed");
				if(windowsTimedMatch)
					RecordProperty("windowsSimultaneousTurns", "passed");
				if(!cacheMatchRequested && !interruptActiveMatch)
					RecordProperty("negotiatedAndLegacyCompleteMatch", "passed");
				if(installedJoinPayload)
					RecordProperty("installedOnlyMatchZeroPayload", "passed");
#if defined(_WIN32) && !defined(VCMI_MOBILE)
				if(lostHostAfterMatch)
				{
					ASSERT_TRUE(installedJoinPayload.has_value());
					const char * stagedConfig = std::getenv("VCMI_LAN_TEST_WINDOWS_STAGED_CONFIG");
					ASSERT_NE(stagedConfig, nullptr);
					ASSERT_NE(requiredMod, nullptr);
					const auto stagedData = std::filesystem::path(stagedConfig).parent_path();
					ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(stagedData, requiredMod,
						syncedMods->archives.at(requiredMod).sha256));
					ASSERT_FALSE(std::filesystem::exists(stagedData / "Mods" / requiredMod));
					RecordProperty(interruptActiveMatch ? "windowsMatchHostLossDuringTurn"
						: "windowsMatchHostLossAfterResult", "passed");
					if(windowsTimedMatch && interruptActiveMatch)
					{
						ASSERT_TRUE(resumedConnection.turnConfirmation.pending.has_value());
						ASSERT_EQ(resumedConnection.turnConfirmation.accepted.size(), 1U);
						RecordProperty("windowsTimedHostLossDuringPendingTurn", "passed");
					}
				}
#endif
			}
			return;
		}
	}

	// Leaving the second player must not evict the first relaunched guest.
	concurrentPlayer.connection->close();
	network->getContext().restart();
	network->getContext().run_for(std::chrono::seconds(2));
	PreviewGuest remainingPlayers(true);
	network->getContext().restart();
	network->connectToRemote(remainingPlayers, resumedTarget->hostname, resumedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(remainingPlayers.error.empty()) << remainingPlayers.error;
	const auto * remainingLobby = dynamic_cast<LobbyModSyncPreview *>(remainingPlayers.response.get());
	ASSERT_NE(remainingLobby, nullptr);
	EXPECT_EQ(remainingLobby->participantNames.size(), 2);
	EXPECT_EQ(std::count(remainingLobby->participantNames.begin(), remainingLobby->participantNames.end(),
		"LAN integration guest"), 1);
	EXPECT_EQ(std::count(remainingLobby->participantNames.begin(), remainingLobby->participantNames.end(),
		"LAN concurrent guest"), 0);
	remainingPlayers.connection->close();

	resumedConnection.connection->close();
	relaunchedGuest.restoreLanSession();
	ModsPresetState restoredGuest(true);
	EXPECT_EQ(restoredGuest.getActivePreset(), personalName);
	EXPECT_EQ(restoredGuest.exportCurrentPreset().toCompactString(), personalPreset);
	EXPECT_EQ(restoredGuest.getAllPresets(), personalPresets);
	EXPECT_EQ(restoredGuest.getActiveMods(), personalMods);

	// Join the same independent LAN host a second time. After the first match
	// the player's personal root mods and submods must not leak into this join,
	// and the previously installed host mod needs activation, not a download.
	ModsPresetState repeatedGuest(true);
	repeatedGuest.prepareInstalledOnlyLanSession(localOnly, savedHost);
	const std::string repeatedToken = LanRelaunchToken::generate();
	repeatedGuest.prepareControlledRelaunch(repeatedToken);
	ModManager repeatedRelaunch(JsonNode(), true, {}, repeatedToken);
	const auto repeatedTarget = repeatedRelaunch.consumeLanRejoinTarget();
	ASSERT_TRUE(repeatedTarget.has_value());
	EXPECT_EQ(repeatedTarget->approvedHostModsSha256, savedHost.approvedHostModsSha256);
	EXPECT_TRUE(localOnly.downloadOrUpdate.empty());
	EXPECT_TRUE(localOnly.matchesResolvedHostMods(syncedMods->mods, repeatedRelaunch.getActiveMods()))
		<< "Second LAN join loaded a different mod set";

	PreviewGuest repeatedPreview(true);
	network->getContext().restart();
	network->connectToRemote(repeatedPreview, repeatedTarget->hostname, repeatedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(repeatedPreview.error.empty()) << repeatedPreview.error;
	const auto * repeatedHost = dynamic_cast<LobbyModSyncPreview *>(repeatedPreview.response.get());
	ASSERT_NE(repeatedHost, nullptr);
	EXPECT_EQ(ModVerificationInfo::fingerprintLanHostOffer(repeatedHost->mods, repeatedHost->archives),
		repeatedTarget->approvedHostModsSha256);

	JoinGuest repeatedConnection;
	repeatedConnection.uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix)
		+ repeatedTarget->approvedHostModsSha256 + ":" + repeatedConnection.uuid;
	network->getContext().restart();
	network->connectToRemote(repeatedConnection, repeatedTarget->hostname, repeatedTarget->port);
	network->getContext().run_for(std::chrono::seconds(4));
	ASSERT_TRUE(repeatedConnection.joined) << "Second join to independent LAN host failed: " << repeatedConnection.error;
	EXPECT_EQ(repeatedConnection.assignedHostId, originalHostId);
	repeatedConnection.connection->close();
	repeatedRelaunch.restoreLanSession();
	ModsPresetState restoredAgain(true);
	EXPECT_EQ(restoredAgain.getActivePreset(), personalName);
	EXPECT_EQ(restoredAgain.exportCurrentPreset().toCompactString(), personalPreset);
	EXPECT_EQ(restoredAgain.getAllPresets(), personalPresets);
	EXPECT_EQ(restoredAgain.getActiveMods(), personalMods);
	if(installedJoinPayload)
		EXPECT_EQ(hostPayloadBytes(), *installedJoinPayload)
			<< "Repeated installed-only join transmitted an archive";

#if defined(__linux__) && !defined(VCMI_MOBILE)
	if(std::getenv("VCMI_LAN_TEST_GUI_CLIENT"))
	{
		// Unlike the headless process test, this starts the real SDL client under
		// a virtual display and observes its automatic join on the live server.
		// The host is already registered, with lan-ci-fixture active.
		ASSERT_NE(requiredMod, nullptr);
		namespace fs = std::filesystem;
		const auto executable = fs::current_path() / "vcmiclient";
		ASSERT_TRUE(fs::is_regular_file(executable));
		// The acceptance runner owns an isolated workspace. Keep this fixture's
		// evidence there so its --keep and failure diagnostics include client logs.
		const char * evidenceWorkspace = std::getenv("VCMI_LAN_TEST_GUI_WORKSPACE");
		const bool preserveEvidence = evidenceWorkspace && *evidenceWorkspace;
		const auto sandbox = preserveEvidence ? fs::path(evidenceWorkspace)
			: fs::temp_directory_path() / ("vcmi-lan-gui-" + LanRelaunchToken::generate());
		ASSERT_FALSE(fs::exists(sandbox));
		const auto configRoot = sandbox / "config";
		const auto modSettings = configRoot / "vcmi" / "modSettings.json";
		ASSERT_TRUE(fs::create_directories(modSettings.parent_path()));
		const auto removeSandbox = vstd::makeScopeGuard([&]()
		{
			if(!preserveEvidence)
			{
				std::error_code error;
				fs::remove_all(sandbox, error);
			}
		});

		JsonNode original;
		original["activePreset"].String() = "personal";
		original["presets"]["personal"]["mods"].Vector().emplace_back("vcmi");
		original["presets"]["personal"]["mods"].Vector().emplace_back("core");
		// vcmitest loads a test-only entity library. If the real host advertises
		// it, both real desktop guests must resolve the same IDs in game state.
		// Keep it in their original fixture presets; it is not a transferred mod.
		const bool sharedTestFixture = syncedMods->mods.contains("vcmi-test");
		if(sharedTestFixture)
			original["presets"]["personal"]["mods"].Vector().emplace_back("vcmi-test");
		original["presets"]["personal"]["settings"].Struct();
		original["presets"]["personal"]["settings"]["lan-ci-extra"]["units"].Bool() = false;
		JsonNode staged = original;
		LanModSessionState::begin(staged);
		// The live host requires both active mod roots and its enabled submod.
		// A fixture that only activates requiredMod cannot pass the real lobby gate.
		const ModSyncPlan installed = localOnly;
		ASSERT_TRUE(installed.activate.contains(requiredMod));
		LanModSessionState::applyInstalledOnlyPlan(staged, installed);
		const std::string guiGuestName = "LAN GUI relaunch guest";
		LanModSessionState::setRejoinTarget(staged,
			{hostAddress, static_cast<std::uint16_t>(port), true, {guiGuestName}, false,
				ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives)});
		const std::string token = LanRelaunchToken::generate();
		LanModSessionState::prepareControlledRelaunch(staged, token);
		const std::string originalBytes = original.toCompactString();
		ASSERT_TRUE(AtomicModSettings::replace(modSettings, originalBytes));
		// Match mode must exercise the installed-only Join button, not seed a LAN session.
		// Lobby-only mode retains the controlled-relaunch fault-injection fixture.
		const bool freshInstalledJoin = std::getenv("VCMI_LAN_TEST_START_MAP") != nullptr;
		const bool freshDownloadMatch = std::getenv("VCMI_LAN_TEST_GUI_FRESH_MATCH") != nullptr;
		ASSERT_TRUE(!freshDownloadMatch || (freshInstalledJoin && !std::getenv("VCMI_LAN_TEST_SILENT_HOST_PID")));
		if(!freshInstalledJoin)
		{
			ASSERT_TRUE(LanModRecoveryJournal::persist(modSettings, originalBytes));
			ASSERT_TRUE(AtomicModSettings::replace(modSettings, staged.toCompactString()));
		}
		else
		{
			JsonNode playerSettings;
			playerSettings["general"]["playerName"].String() = guiGuestName;
			ASSERT_TRUE(AtomicModSettings::replace(modSettings.parent_path() / "settings.json", playerSettings.toCompactString()));
		}

		// A second desktop process must connect to the same live host at the
		// same time, but with its own durable LAN preset and one-shot token.
		std::string secondGuiGuestName;
		std::optional<std::uint64_t> guiArchivePayloadAfterJoin;
		std::optional<fs::file_time_type> guiArchiveWriteTimeAfterJoin;
		pid_t secondGuiGroup = -1;
		const auto stopSecondClient = vstd::makeScopeGuard([&]()
		{
			if(secondGuiGroup > 0)
				::kill(-secondGuiGroup, SIGKILL);
		});
		const auto secondConfigRoot = sandbox / "second-config";
		const auto secondModSettings = secondConfigRoot / "vcmi" / "modSettings.json";
		ASSERT_TRUE(fs::create_directories(secondModSettings.parent_path()));

		// Give each real GUI process an independent user-data and cache root.
		// Only locally owned game resources are linked; installed fixture mods
		// are copied, so the two guests cannot share a downloaded ZIP by accident.
		const auto sharedUserData = fs::absolute(fs::path(VCMIDirs::get().userDataPath().native()));
		const auto firstDataHome = sandbox / "first-data";
		const auto secondDataHome = sandbox / "second-data";
		const auto firstCacheHome = sandbox / "first-cache";
		const auto firstLogs = freshInstalledJoin ? firstCacheHome / "vcmi" : sandbox;
		const auto secondCacheHome = sandbox / "second-cache";
		const auto secondLogs = secondCacheHome / "vcmi";
		const char * secondRequiredMod = std::getenv("VCMI_LAN_TEST_SECOND_MOD");
		ASSERT_NE(secondRequiredMod, nullptr);
		ASSERT_NE(secondSubmod, nullptr);
		const std::string cachedRootId = secondRequiredMod;
		const std::string cachedSubmodId = secondSubmod;
		ASSERT_TRUE(cachedSubmodId.starts_with(cachedRootId + "."));
		const auto cachedSubmodSetting = cachedSubmodId.substr(cachedRootId.size() + 1);
		const auto stageIsolatedGuestData = [&](const fs::path & dataHome, bool installAllRequiredMods)
		{
			const auto userData = dataHome / "vcmi";
			fs::create_directories(userData / "Mods");
			for(const auto & entry : fs::directory_iterator(sharedUserData))
			{
				if(!entry.is_directory())
					continue;
				std::string name = entry.path().filename().string();
				std::transform(name.begin(), name.end(), name.begin(),
					[](unsigned char c){ return static_cast<char>(std::tolower(c)); });
				if(name == "data" || name == "maps" || name == "mp3" || name == "video" || name == "music")
					fs::create_directory_symlink(entry.path(), userData / entry.path().filename());
			}
			for(const auto & modId : {std::string(requiredMod), std::string(secondRequiredMod)})
			{
				if(!installAllRequiredMods && modId == cachedRootId)
					continue; // The second GUI must load this root from its own verified cache.
				const auto source = sharedUserData / "Mods" / modId;
				if(!fs::is_directory(source))
					throw std::runtime_error("LAN GUI fixture is missing installed mod: " + modId);
				fs::copy(source, userData / "Mods" / modId, fs::copy_options::recursive);
			}
			if(sharedTestFixture)
			{
				const auto source = fs::current_path() / "test" / "testdata" / "vcmi-test";
				if(!fs::is_regular_file(source / "mod.json"))
					throw std::runtime_error("Missing staged vcmi-test entity library");
				fs::copy(source, userData / "Mods" / "vcmi-test", fs::copy_options::recursive);
			}
		};
		ASSERT_NO_THROW(stageIsolatedGuestData(firstDataHome, true));
		ASSERT_NO_THROW(stageIsolatedGuestData(secondDataHome, false));
		ASSERT_FALSE(fs::exists(firstDataHome / "vcmi" / "lan-mod-shares"));
		ASSERT_FALSE(fs::exists(secondDataHome / "vcmi" / "lan-mod-shares"));
		ASSERT_FALSE(fs::is_symlink(firstDataHome / "vcmi" / "Mods" / requiredMod));
		ASSERT_TRUE(fs::is_regular_file(secondDataHome / "vcmi" / "Mods" / requiredMod / "mod.json"));
		ASSERT_FALSE(fs::exists(secondDataHome / "vcmi" / "Mods" / cachedRootId));
		ASSERT_NE(fs::canonical(firstDataHome), fs::canonical(secondDataHome));

		const auto cachedOffer = syncedMods->archives.find(cachedRootId);
		ASSERT_NE(cachedOffer, syncedMods->archives.end());
		const auto secondUserData = secondDataHome / "vcmi";
		JsonNode secondOriginal = original;
		secondOriginal["activePreset"].String() = "second-personal";
		secondOriginal["presets"]["second-personal"] = secondOriginal["presets"]["personal"];

		// Exercise the real post-relaunch compatibility gate before the two
		// successful joins. A suspended host would also time out any already joined
		// GUI guest, so run rejection and cancellation cases before either gameplay client joins.
		// The approved offer represents a different manifest
		// from the one served by this live host; the guest must restore its
		// entire personal preset collection without registering as a player.
		// Cancel a valid pending preview while the real host is suspended; also
		// exercise the native timeout independently in silent-host mode.
		const char * silentHostForPreview = std::getenv("VCMI_LAN_TEST_SILENT_HOST_PID");
		const char * cancelHostForPreview = std::getenv("VCMI_LAN_TEST_GUI_HOST_PID");
		bool cancelledInstalledProfile = false;
		bool recoveredFullRoomProfile = false;
		bool recoveredRefusedProfile = false;
		enum class PreviewFailure { STALE_OFFER, CONTENT_MISMATCH, CANCEL, TIMEOUT, FULL_ROOM, CONNECTION_REFUSED };
		for(const auto failure : {PreviewFailure::STALE_OFFER, PreviewFailure::CONTENT_MISMATCH, PreviewFailure::CANCEL, PreviewFailure::TIMEOUT, PreviewFailure::FULL_ROOM, PreviewFailure::CONNECTION_REFUSED})
		{
			const bool silentPreview = failure == PreviewFailure::TIMEOUT;
			const bool cancelPreview = failure == PreviewFailure::CANCEL;
			const char * suspendedHost = silentPreview ? silentHostForPreview : (cancelPreview ? cancelHostForPreview : nullptr);
			const bool changedContent = failure == PreviewFailure::CONTENT_MISMATCH;
			const bool fullRoom = failure == PreviewFailure::FULL_ROOM;
			const bool connectionRefused = failure == PreviewFailure::CONNECTION_REFUSED;
			// Change only the synthetic CI mod in a disposable, isolated profile.
			if(freshDownloadMatch || ((silentPreview || cancelPreview) && !suspendedHost)
				|| (changedContent && std::string(requiredMod) != "lan-ci-fixture")
				|| (fullRoom && !freshInstalledJoin))
				continue;
			const std::string profilePrefix = connectionRefused ? "refused-preview-" : silentPreview ? "silent-preview-" : (cancelPreview ? "cancel-preview-"
				: (changedContent ? "changed-content-" : (fullRoom ? "full-room-" : "rejected-")));
			// Reuse the installed-only profile for rejection, cancellation and full-room
			// rollback, then join and play with that same profile.
			const bool reuseInstalledProfile = freshInstalledJoin && (failure == PreviewFailure::STALE_OFFER || cancelPreview || fullRoom || connectionRefused);
			const auto rejectedConfig = reuseInstalledProfile ? configRoot : sandbox / (profilePrefix + "config");
			const auto rejectedData = reuseInstalledProfile ? firstDataHome : sandbox / (profilePrefix + "data");
			const auto rejectedCache = reuseInstalledProfile ? firstCacheHome : sandbox / (profilePrefix + "cache");
			const auto rejectedLogs = sandbox / (profilePrefix + "logs");
			const auto rejectedSettings = rejectedConfig / "vcmi" / "modSettings.json";
			fs::create_directories(rejectedSettings.parent_path());
			ASSERT_TRUE(fs::create_directories(rejectedLogs));
			if(!reuseInstalledProfile)
				ASSERT_NO_THROW(stageIsolatedGuestData(rejectedData, true));

			const auto privateDefinition = rejectedData / "vcmi" / "Mods" / requiredMod / "mod.json";
			std::string changedDefinition;
			if(changedContent)
			{
				ASSERT_FALSE(reuseInstalledProfile);
				std::string originalDefinition;
				{
					std::ifstream input(privateDefinition, std::ios::binary);
					ASSERT_TRUE(input);
					originalDefinition.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
				}
				JsonNode definition(originalDefinition.data(), originalDefinition.size(), "Isolated LAN gameplay fixture");
				const auto version = definition["version"].String();
				ASSERT_FALSE(version.empty());
				// A legitimate gameplay setting changes the checksum without changing mod ID/version.
				definition["settings"]["heroes"]["baseScoutingRange"].Integer() = 9;
				EXPECT_EQ(definition["version"].String(), version);
				changedDefinition = definition.toCompactString();
				ASSERT_TRUE(AtomicModSettings::replace(privateDefinition, changedDefinition));
			}

			JsonNode rejectedOriginal = reuseInstalledProfile ? original : secondOriginal;
			JsonNode rejectedStaged = rejectedOriginal;
			LanModSessionState::begin(rejectedStaged);
			LanModSessionState::applyInstalledOnlyPlan(rejectedStaged, installed);
			auto approvedFingerprint = ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives);
			ASSERT_EQ(approvedFingerprint.size(), 64U);
			if(failure == PreviewFailure::STALE_OFFER)
				approvedFingerprint[0] = approvedFingerprint[0] == '0' ? '1' : '0';
			const std::string rejectedName = reuseInstalledProfile ? guiGuestName
				: (connectionRefused ? "LAN GUI refused preview guest" : silentPreview ? "LAN GUI silent preview guest"
					: (cancelPreview ? "LAN GUI cancelled preview guest"
						: (changedContent ? "LAN GUI different content guest"
							: (fullRoom ? "LAN GUI full room guest" : "LAN GUI stale offer guest"))));
			// Reserve a loopback TCP port without listening. The client must see a
			// real connection refusal, not a missing preview on an established socket.
			using Tcp = boost::asio::ip::tcp;
			Tcp::acceptor refusedEndpoint(network->getContext());
			std::string rejoinAddress = hostAddress;
			auto rejoinPort = static_cast<std::uint16_t>(port);
			if(connectionRefused)
			{
				refusedEndpoint.open(Tcp::v4());
				refusedEndpoint.bind(Tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
				rejoinAddress = "127.0.0.1";
				rejoinPort = refusedEndpoint.local_endpoint().port();
			}
			LanModSessionState::setRejoinTarget(rejectedStaged,
				{rejoinAddress, rejoinPort, true, {rejectedName}, false, approvedFingerprint});
			const auto rejectedToken = LanRelaunchToken::generate();
			LanModSessionState::prepareControlledRelaunch(rejectedStaged, rejectedToken);
			const auto rejectedOriginalBytes = rejectedOriginal.toCompactString();
			ASSERT_TRUE(AtomicModSettings::replace(rejectedSettings, rejectedOriginalBytes));
			ASSERT_TRUE(LanModRecoveryJournal::persist(rejectedSettings, rejectedOriginalBytes));
			ASSERT_TRUE(AtomicModSettings::replace(rejectedSettings, rejectedStaged.toCompactString()));

			const auto payloadBeforeRejectedRejoin = hostPayloadBytes();
			JoinGuest seatHolder;
			const auto releaseSeats = vstd::makeScopeGuard([&]()
			{
				if(seatHolder.connection && !seatHolder.disconnected)
				{
					seatHolder.connection->close();
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(500));
				}
			});
			if(fullRoom)
			{
				// The approved mod list stays unchanged while the last seats are taken.
				const char * mapResource = std::getenv("VCMI_LAN_TEST_START_MAP");
				ASSERT_NE(mapResource, nullptr);
				auto capacityMap = std::make_shared<CMapInfo>();
				ASSERT_NO_THROW(capacityMap->mapInit(mapResource));
				ASSERT_GE(capacityMap->amountOfHumanControllablePlayers, 3U);
				LobbySetMap selectCapacityMap;
				selectCapacityMap.mapInfo = capacityMap;
				host.peer->sendPack(selectCapacityMap);
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(500));

				PreviewGuest openRoom(true);
				network->getContext().restart();
				network->connectToRemote(openRoom, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_TRUE(openRoom.error.empty()) << openRoom.error;
				const auto * open = dynamic_cast<LobbyModSyncPreview *>(openRoom.response.get());
				ASSERT_NE(open, nullptr);
				ASSERT_EQ(open->humanPlayerSlots, capacityMap->amountOfHumanControllablePlayers);
				ASSERT_EQ(open->participantNames.size(), 1U);
				ASSERT_TRUE(open->acceptingPlayers);
				ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(open->mods, open->archives), approvedFingerprint);
				openRoom.connection->close();

				seatHolder.uuid = "00000000-0000-4000-8000-000000000098";
				seatHolder.playerName = "LAN rejoin temporary capacity holder";
				for(std::size_t seat = 2; seat < open->humanPlayerSlots; ++seat)
					seatHolder.additionalPlayerNames.push_back("LAN rejoin temporary seat " + std::to_string(seat));
				network->getContext().restart();
				network->connectToRemote(seatHolder, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(seatHolder.joined) << seatHolder.error;

				PreviewGuest occupiedRoom(true);
				network->getContext().restart();
				network->connectToRemote(occupiedRoom, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_TRUE(occupiedRoom.error.empty()) << occupiedRoom.error;
				const auto * occupied = dynamic_cast<LobbyModSyncPreview *>(occupiedRoom.response.get());
				ASSERT_NE(occupied, nullptr);
				ASSERT_EQ(occupied->getJoinAvailability(1), LobbyModSyncPreview::JoinAvailability::FULL);
				ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(occupied->mods, occupied->archives), approvedFingerprint);
				occupiedRoom.connection->close();
			}

			pid_t silentPreviewPid = -1;
			if(suspendedHost)
			{
				silentPreviewPid = static_cast<pid_t>(std::stol(suspendedHost));
				ASSERT_GT(silentPreviewPid, 1);
				ASSERT_EQ(::kill(silentPreviewPid, SIGSTOP), 0);
			}
			const auto resumePreviewHost = vstd::makeScopeGuard([&]() { if(silentPreviewPid > 1) ::kill(silentPreviewPid, SIGCONT); });

			pid_t rejectedPid = ::fork();
			if(rejectedPid == 0)
			{
				if(::setpgid(0, 0) != 0)
					::_exit(126);
				::setenv("XDG_CONFIG_HOME", rejectedConfig.c_str(), 1);
				::setenv("XDG_DATA_HOME", rejectedData.c_str(), 1);
				::setenv("XDG_CACHE_HOME", rejectedCache.c_str(), 1);
				::setenv("SDL_AUDIODRIVER", "dummy", 1);
				::execl(executable.c_str(), executable.c_str(), "--nointro",
					"--logLocation", rejectedLogs.c_str(), "--lan-relaunch-token", rejectedToken.c_str(),
					static_cast<char *>(nullptr));
				::_exit(127);
			}
			ASSERT_GT(rejectedPid, 0);
			const pid_t rejectedGroup = rejectedPid;
			const auto restoredLog = rejectedCache / "vcmi" / "VCMI_Client_log.txt";
			ASSERT_FALSE(fs::exists(restoredLog));
			const auto stopRejected = vstd::makeScopeGuard([&]()
			{
				::kill(-rejectedGroup, SIGKILL);
				if(rejectedPid > 0)
				{
					::kill(rejectedPid, SIGKILL);
					int status = 0;
					while(::waitpid(rejectedPid, &status, 0) == -1 && errno == EINTR) {}
				}
				// The later normal Join must observe a new process log, not the
				// replacement client's initialization from the rejection scenario.
				if(reuseInstalledProfile)
				{
					std::error_code error;
					fs::remove(restoredLog, error);
					EXPECT_FALSE(error);
				}
			});

			bool rejectedRestored = false;
			bool previewConnected = false;
			bool previewTimedOut = false;
			bool cancellationSent = false;
			bool rejectedExited = false;
			int rejectedStatus = 0;
			std::string rejectedOutput;
			std::string restoredOutput;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(silentPreview ? 280 : 90);
			while(std::chrono::steady_clock::now() < deadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				if(rejectedPid > 0 && ::waitpid(rejectedPid, &rejectedStatus, WNOHANG) == rejectedPid)
				{
					rejectedExited = true;
					rejectedPid = -1;
				}
				std::ifstream log(rejectedLogs / "VCMI_Client_log.txt");
				rejectedOutput.assign(std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>());
				previewConnected = previewConnected || rejectedOutput.find("Connection established") != std::string::npos;
				previewTimedOut = previewTimedOut || rejectedOutput.find("TCP receive inactivity timeout; closing connection") != std::string::npos;
				if(cancelPreview && previewConnected && !cancellationSent && rejectedPid > 0)
				{
					const auto pidText = std::to_string(rejectedPid);
					const pid_t inputPid = ::fork();
					if(inputPid == 0)
					{
						::execlp("xdotool", "xdotool", "search", "--all", "--onlyvisible",
							"--pid", pidText.c_str(), "--limit", "1", "windowfocus", "%1",
							"key", "--window", "0", "--clearmodifiers", "Escape", static_cast<char *>(nullptr));
						::_exit(127);
					}
					ASSERT_GT(inputPid, 0);
					int inputStatus = 0;
					pid_t waited;
					do { waited = ::waitpid(inputPid, &inputStatus, 0); } while(waited == -1 && errno == EINTR);
					cancellationSent = waited == inputPid && WIFEXITED(inputStatus) && WEXITSTATUS(inputStatus) == 0;
				}
				std::ifstream restarted(restoredLog);
				restoredOutput.assign(std::istreambuf_iterator<char>(restarted), std::istreambuf_iterator<char>());
				std::ifstream input(rejectedSettings, std::ios::binary);
				const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
				if(!bytes.empty())
				{
					const JsonNode state(bytes.data(), bytes.size(), "Rejected GUI LAN rejoin settings");
					rejectedRestored = state["lanSession"].isNull()
						&& state["activePreset"].String() == rejectedOriginal["activePreset"].String()
						&& state["presets"].toCompactString() == rejectedOriginal["presets"].toCompactString();
				}
				if(rejectedRestored && (previewConnected || connectionRefused) && rejectedExited
					&& (!connectionRefused || rejectedOutput.find("LAN connection failed before registration; restored personal mod preset") != std::string::npos)
					&& rejectedOutput.find("Restarted client with personal mods, process ID:") != std::string::npos
					&& restoredOutput.find("Initialization of VCMI (together):") != std::string::npos
					&& (!silentPreview || previewTimedOut)
					&& (!cancelPreview || (cancellationSent
						&& rejectedOutput.find("LAN remote join cancelled before lobby registration") != std::string::npos))
					&& !fs::exists(LanModRecoveryJournal::pathForSettings(rejectedSettings)))
					break;
			}
			if(connectionRefused)
			{
				ASSERT_FALSE(previewConnected) << "The reserved TCP endpoint must refuse the connection";
				const auto restoredAfterRefusal = rejectedOutput.find("LAN connection failed before registration; restored personal mod preset");
				ASSERT_NE(restoredAfterRefusal, std::string::npos);
				EXPECT_LT(restoredAfterRefusal, rejectedOutput.find("Restarted client with personal mods, process ID:"));
			}
			else
				ASSERT_TRUE(previewConnected) << rejectedName << " did not establish TCP";
			ASSERT_TRUE(rejectedRestored) << rejectedName << " did not restore all personal presets";
			ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(rejectedSettings)));
			ASSERT_TRUE(rejectedExited && WIFEXITED(rejectedStatus) && WEXITSTATUS(rejectedStatus) == 0)
				<< "Rejected automatic join did not cleanly exit the temporary-preset client";
			ASSERT_NE(rejectedOutput.find("Restarted client with personal mods, process ID:"), std::string::npos);
			ASSERT_NE(restoredOutput.find("Initialization of VCMI (together):"), std::string::npos)
				<< "Replacement client did not actually load the personal preset";
			ASSERT_EQ(restoredOutput.find("Loading mod: OK (" + std::string(requiredMod) + ")"), std::string::npos);
			ASSERT_EQ(restoredOutput.find("Loading mod: OK (" + cachedRootId + ")"), std::string::npos);
			ASSERT_EQ(restoredOutput.find("Rejoining selected LAN host after mod preset relaunch"), std::string::npos)
				<< "The restored client must not replay the rejected automatic join";
			if(silentPreview)
			{
				EXPECT_TRUE(previewTimedOut) << "Pre-lobby rollback must follow a native TCP receive timeout";
				const auto restoredAfterTransportLoss = rejectedOutput.find("LAN transport disconnected before registration; restored personal mod preset");
				ASSERT_NE(restoredAfterTransportLoss, std::string::npos);
				EXPECT_LT(restoredAfterTransportLoss, rejectedOutput.find("Restarted client with personal mods, process ID:"));
				EXPECT_EQ(::kill(silentPreviewPid, 0), 0);
			}
			if(cancelPreview)
			{
				ASSERT_TRUE(cancellationSent) << "Could not cancel the real connecting screen";
				ASSERT_FALSE(previewTimedOut) << "Player cancellation must not wait for the TCP receive timeout";
				const auto cancelledAt = rejectedOutput.find("LAN remote join cancelled before lobby registration");
				ASSERT_NE(cancelledAt, std::string::npos);
				EXPECT_LT(cancelledAt, rejectedOutput.find("Restarted client with personal mods, process ID:"))
					<< "The remote connection must be cancelled before the personal client is relaunched";
				ASSERT_EQ(::kill(silentPreviewPid, 0), 0);
				cancelledInstalledProfile = reuseInstalledProfile;
			}
			if(!silentPreview && !cancelPreview && !connectionRefused)
			{
				const auto rejectedOnGui = rejectedOutput.find("LAN automatic rejoin rejection on GUI thread");
				ASSERT_NE(rejectedOnGui, std::string::npos);
				EXPECT_LT(rejectedOnGui, rejectedOutput.find("Restarted client with personal mods, process ID:"))
					<< "The rejected preview must complete GUI recovery before restarting the personal client";
			}
			ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), rejectedName), 0)
				<< rejectedName << " must not register before a valid preview response";
			if(changedContent)
			{
				ASSERT_NE(rejectedOutput.find("LAN rejoin rejected: gameplay content differs for mod " + std::string(requiredMod)), std::string::npos)
					<< "An unchanged host offer must be rejected specifically for differing loaded content";
				std::ifstream input(privateDefinition, std::ios::binary);
				ASSERT_TRUE(input);
				const std::string after((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
				EXPECT_EQ(after, changedDefinition) << "Recovery must not overwrite the privately installed mod";
			}
			ASSERT_EQ(hostPayloadBytes(), payloadBeforeRejectedRejoin);
			if(fullRoom)
			{
				ASSERT_NE(rejectedOutput.find("LAN automatic rejoin rejected: room status full"), std::string::npos);
				seatHolder.connection->close();
				bool seatsReleased = false;
				const auto releaseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
				while(!seatsReleased && std::chrono::steady_clock::now() < releaseDeadline)
				{
					PreviewGuest reopened(true);
					network->getContext().restart();
					network->connectToRemote(reopened, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_TRUE(reopened.error.empty()) << reopened.error;
					const auto * room = dynamic_cast<LobbyModSyncPreview *>(reopened.response.get());
					ASSERT_NE(room, nullptr);
					seatsReleased = room->participantNames.size() == 1
						&& room->getJoinAvailability(1) == LobbyModSyncPreview::JoinAvailability::OPEN;
					reopened.connection->close();
				}
				ASSERT_TRUE(seatsReleased);
				recoveredFullRoomProfile = reuseInstalledProfile;
			}
			if(connectionRefused)
				recoveredRefusedProfile = reuseInstalledProfile;
			RecordProperty(connectionRefused ? "guiRefusedPreviewPersonalReload" : silentPreview ? "guiSilentPreviewPersonalReload"
				: (cancelPreview ? "guiCancelledPreviewPersonalReload"
					: (changedContent ? "guiChangedGameplayContentPersonalReload"
						: (fullRoom ? "guiFullRoomRejoinPersonalReload" : "guiRejectedOfferPersonalReload"))), "passed");
		}

		ASSERT_NE(hostLog, nullptr);
		ASSERT_TRUE(fs::is_regular_file(hostLog));



		// A compatible personal preset needs no relaunch. Withdraw a published
		// archive after this client's preview: Join must refresh the full offer
		// and register without further approval or archive transfer.
		if(freshInstalledJoin && !freshDownloadMatch)
		{
			const auto directConfig = sandbox / "direct-config";
			const auto directData = sandbox / "direct-data";
			const auto directCache = sandbox / "direct-cache";
			const auto directLogs = directCache / "vcmi";
			const auto directSettings = directConfig / "vcmi" / "modSettings.json";
			ASSERT_TRUE(fs::create_directories(directSettings.parent_path()));
			ASSERT_NO_THROW(stageIsolatedGuestData(directData, true));
			JsonNode directOriginal = original;
			directOriginal["presets"]["personal"] = staged["presets"][staged["activePreset"].String()];
			ASSERT_TRUE(directOriginal["lanSession"].isNull());
			ASSERT_TRUE(AtomicModSettings::replace(directSettings, directOriginal.toCompactString()));
			const std::string directName = "LAN GUI refresh registration guest";
			JsonNode directPlayer;
			directPlayer["general"]["playerName"].String() = directName;
			ASSERT_TRUE(AtomicModSettings::replace(directSettings.parent_path() / "settings.json", directPlayer.toCompactString()));
			const auto payloadBefore = hostPayloadBytes();
			const auto portText = std::to_string(port);
			const char * shareDirectory = std::getenv("VCMI_LAN_TEST_HOST_SHARE_DIR");
			ASSERT_NE(shareDirectory, nullptr);
			ASSERT_TRUE(cachedRootId == "lan-ci-fixture" || cachedRootId == "lan-ci-extra");
			const fs::path liveShare = fs::path(shareDirectory) / (cachedRootId + ".zip");
			const fs::path withdrawn = liveShare.string() + ".registration-withdrawn";
			ASSERT_TRUE(fs::is_regular_file(liveShare));
			ASSERT_FALSE(fs::exists(withdrawn));
			const auto restoreShare = vstd::makeScopeGuard([&]()
			{
				if(fs::exists(withdrawn))
				{
					std::error_code error;
					fs::rename(withdrawn, liveShare, error);
					EXPECT_FALSE(error);
				}
			});
			pid_t directPid = -1;
			const auto launchDirect = [&](const std::string & address, const std::string & targetPort)
			{
				directPid = ::fork();
				if(directPid == 0)
				{
					::setenv("XDG_CONFIG_HOME", directConfig.c_str(), 1);
					::setenv("XDG_DATA_HOME", directData.c_str(), 1);
					::setenv("XDG_CACHE_HOME", directCache.c_str(), 1);
					::setenv("SDL_AUDIODRIVER", "dummy", 1);
					::execl(executable.c_str(), executable.c_str(), "--nointro",
						"--lan-preview-host", address.c_str(), "--lan-preview-port", targetPort.c_str(),
						static_cast<char *>(nullptr));
					::_exit(127);
				}
				return directPid > 0;
			};
			const auto stopDirect = vstd::makeScopeGuard([&]()
			{
				if(directPid > 0)
				{
					::kill(directPid, SIGKILL);
					int status = 0;
					while(::waitpid(directPid, &status, 0) == -1 && errno == EINTR) {}
				}
			});
			const auto readDirectLog = [&]()
			{
				std::ifstream input(directLogs / "VCMI_Client_log.txt");
				return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			};
			const auto waitForMarker = [&](const std::string & marker, std::size_t offset)
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
				while(std::chrono::steady_clock::now() < deadline)
				{
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(250));
					int status = 0;
					if(::waitpid(directPid, &status, WNOHANG) == directPid)
					{
						directPid = -1;
						return false;
					}
					if(readDirectLog().find(marker, offset) != std::string::npos)
						return true;
				}
				return false;
			};
			const auto sendEnter = [&]()
			{
				const auto pidText = std::to_string(directPid);
				const pid_t inputPid = ::fork();
				if(inputPid == 0)
				{
					::execlp("xdotool", "xdotool", "search", "--all", "--onlyvisible",
						"--pid", pidText.c_str(), "--limit", "1", "windowfocus", "%1",
						"key", "--window", "0", "--clearmodifiers", "Return", static_cast<char *>(nullptr));
					::_exit(127);
				}
				if(inputPid < 0)
					return false;
				int status = 0;
				pid_t waited;
				do { waited = ::waitpid(inputPid, &status, 0); } while(waited == -1 && errno == EINTR);
				return waited == inputPid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
			};
			// A full room still shows the read-only local activation plan. Enter
			// refreshes the room, not the personal preset or the Join registration.
			{
				ASSERT_TRUE(AtomicModSettings::replace(directSettings, originalBytes));
				PreviewGuest openRoom(true);
				network->getContext().restart();
				network->connectToRemote(openRoom, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_TRUE(openRoom.error.empty()) << openRoom.error;
				const auto * open = dynamic_cast<LobbyModSyncPreview *>(openRoom.response.get());
				ASSERT_NE(open, nullptr);
				ASSERT_EQ(open->participantNames.size(), 1U);
				ASSERT_GE(open->humanPlayerSlots, 3U);
				ASSERT_TRUE(open->hasCapacityFor(1));
				const auto capacity = open->humanPlayerSlots;
				openRoom.connection->close();

				JoinGuest holder;
				holder.uuid = "00000000-0000-4000-8000-000000000201";
				holder.playerName = "LAN installed-only capacity holder";
				for(std::size_t seat = 2; seat < capacity; ++seat)
					holder.additionalPlayerNames.push_back("LAN installed-only seat " + std::to_string(seat));
				const auto releaseHolder = vstd::makeScopeGuard([&]()
				{
					if(holder.connection && !holder.disconnected)
					{
						holder.connection->close();
						network->getContext().restart();
						network->getContext().run_for(std::chrono::milliseconds(500));
					}
				});
				network->getContext().restart();
				network->connectToRemote(holder, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(holder.joined) << holder.error;

				ASSERT_TRUE(launchDirect(hostAddress, portText));
				const std::string fullPlanMarker = "LAN mod preview full; installed mods ready when seats are available";
				ASSERT_TRUE(waitForMarker(fullPlanMarker, 0));
				const auto beforeRefresh = readDirectLog().size();
				ASSERT_TRUE(sendEnter());
				ASSERT_TRUE(waitForMarker(fullPlanMarker, beforeRefresh));
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName), 0);
				ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(directSettings)));
				holder.connection->close();

				bool reopened = false;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
				while(!reopened && std::chrono::steady_clock::now() < deadline)
				{
					PreviewGuest preview(true);
					network->getContext().restart();
					network->connectToRemote(preview, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_TRUE(preview.error.empty()) << preview.error;
					const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
					ASSERT_NE(room, nullptr);
					reopened = room->participantNames.size() == 1 && room->hasCapacityFor(1);
					preview.connection->close();
				}
				ASSERT_TRUE(reopened);
				const auto beforeOpen = readDirectLog().size();
				ASSERT_TRUE(sendEnter());
				ASSERT_TRUE(waitForMarker("LAN mod preview ready with installed mods only", beforeOpen));
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName), 0);
				ASSERT_EQ(hostPayloadBytes(), payloadBefore);
				ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(directSettings)));
				{
					std::ifstream input(directSettings, std::ios::binary);
					const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
					ASSERT_FALSE(bytes.empty());
					const JsonNode state(bytes.data(), bytes.size(), "Full installed-only LAN preview");
					ASSERT_TRUE(state["lanSession"].isNull());
					ASSERT_EQ(state["activePreset"].String(), original["activePreset"].String());
					ASSERT_EQ(state["presets"].toCompactString(), original["presets"].toCompactString());
				}
				ASSERT_EQ(::kill(directPid, SIGKILL), 0);
				int status = 0;
				while(::waitpid(directPid, &status, 0) == -1 && errno == EINTR) {}
				directPid = -1;
				fs::remove(directLogs / "VCMI_Client_log.txt");
				ASSERT_TRUE(AtomicModSettings::replace(directSettings, directOriginal.toCompactString()));
				RecordProperty("guiFullRoomInstalledOnlyPlanRefresh", "passed");
			}
			// A same-version private mod that is disabled must be rejected in the
			// first preview, not after changing presets and restarting the client.
			if(std::string(requiredMod) == "lan-ci-fixture")
			{
				const auto definitionPath = directData / "vcmi" / "Mods" / requiredMod / "mod.json";
				std::string definitionBytes;
				{
					std::ifstream input(definitionPath, std::ios::binary);
					ASSERT_TRUE(input);
					definitionBytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
				}
				JsonNode definition(definitionBytes.data(), definitionBytes.size(), "Disabled private LAN fixture");
				definition["settings"]["heroes"]["baseScoutingRange"].Integer() = 9;
				const auto changedBytes = definition.toCompactString();
				ASSERT_TRUE(AtomicModSettings::replace(definitionPath, changedBytes));
				ASSERT_TRUE(AtomicModSettings::replace(directSettings, originalBytes));

				ASSERT_TRUE(launchDirect(hostAddress, portText));
				const auto mismatchMarker = "LAN mod preview content mismatch: " + std::string(requiredMod);
				ASSERT_TRUE(waitForMarker(mismatchMarker, 0));
				ASSERT_TRUE(waitForMarker("LAN mod preview awaiting refresh", 0));
				const auto firstPreviewSize = readDirectLog().size();
				ASSERT_TRUE(sendEnter()); // Only Refresh, not Join, may be the default action.
				ASSERT_TRUE(waitForMarker(mismatchMarker, firstPreviewSize));
				ASSERT_TRUE(waitForMarker("LAN mod preview awaiting refresh", firstPreviewSize));
				const auto previewLog = readDirectLog();
				EXPECT_EQ(previewLog.find("LAN mod preview ready with installed mods only"), std::string::npos);
				EXPECT_EQ(previewLog.find("LAN mod preview ready for direct join"), std::string::npos);
				EXPECT_EQ(previewLog.find("LAN mod preview awaiting explicit archive consent"), std::string::npos);
				EXPECT_EQ(previewLog.find("Rejoining selected LAN host after mod preset relaunch"), std::string::npos);
				EXPECT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName), 0);
				EXPECT_EQ(hostPayloadBytes(), payloadBefore);
				EXPECT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(directSettings)));
				{
					std::ifstream input(directSettings, std::ios::binary);
					const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
					ASSERT_FALSE(bytes.empty());
					const JsonNode state(bytes.data(), bytes.size(), "Blocked inactive private LAN preview");
					EXPECT_TRUE(state["lanSession"].isNull());
					EXPECT_EQ(state["activePreset"].String(), original["activePreset"].String());
					EXPECT_EQ(state["presets"].toCompactString(), original["presets"].toCompactString());
				}
				{
					std::ifstream input(definitionPath, std::ios::binary);
					ASSERT_TRUE(input);
					const std::string after((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
					EXPECT_EQ(after, changedBytes);
				}
				ASSERT_EQ(::kill(directPid, SIGKILL), 0);
				int status = 0;
				while(::waitpid(directPid, &status, 0) == -1 && errno == EINTR) {}
				directPid = -1;
				fs::remove(directLogs / "VCMI_Client_log.txt");
				ASSERT_TRUE(AtomicModSettings::replace(definitionPath, definitionBytes));
				ASSERT_TRUE(AtomicModSettings::replace(directSettings, directOriginal.toCompactString()));
				RecordProperty("guiInactiveContentMismatchBeforeRelaunch", "passed");
			}
			// Reserve a loopback port without listening. The real GUI must offer
			// an explicit fresh preview on TCP refusal, including a second refusal.
			// No connection, cache transfer or temporary preset may be created.
			using Tcp = boost::asio::ip::tcp;
			Tcp::acceptor refused(network->getContext());
			refused.open(Tcp::v4());
			refused.bind(Tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
			ASSERT_TRUE(launchDirect("127.0.0.1", std::to_string(refused.local_endpoint().port())));
			ASSERT_TRUE(waitForMarker("LAN connection preview refresh offered", 0));
			const auto refusedLogSize = readDirectLog().size();
			ASSERT_TRUE(sendEnter());
			ASSERT_TRUE(waitForMarker("LAN connection preview refresh offered", refusedLogSize));

			// The same endpoint now accepts TCP but closes before answering the preview.
			// Verify the real client can retry that failed preview as well.
			refused.listen();
			auto previewSocket = std::make_shared<Tcp::socket>(network->getContext());
			auto queryByte = std::make_shared<std::array<char, 1>>();
			auto queryReceived = std::make_shared<bool>(false);
			refused.async_accept(*previewSocket,
				[previewSocket, queryByte, queryReceived](const boost::system::error_code & error)
				{
					if(error)
						return;
					previewSocket->async_read_some(boost::asio::buffer(*queryByte),
						[previewSocket, queryByte, queryReceived](const boost::system::error_code & readError, std::size_t count)
						{
							*queryReceived = !readError && count > 0;
							boost::system::error_code ignored;
							previewSocket->close(ignored);
						});
				});
			const auto disconnectedLogSize = readDirectLog().size();
			ASSERT_TRUE(sendEnter());
			ASSERT_TRUE(waitForMarker("LAN preview disconnect refresh offered", disconnectedLogSize));
			ASSERT_TRUE(*queryReceived);
			RecordProperty("guiTcpPreviewDisconnectRefresh", "passed");
			ASSERT_EQ(hostPayloadBytes(), payloadBefore);
			{
				std::ifstream input(directSettings, std::ios::binary);
				const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
				ASSERT_FALSE(bytes.empty());
				const JsonNode state(bytes.data(), bytes.size(), "Refused GUI LAN preview settings");
				ASSERT_TRUE(state["lanSession"].isNull());
				ASSERT_EQ(state["activePreset"].String(), directOriginal["activePreset"].String());
				ASSERT_EQ(state["presets"].toCompactString(), directOriginal["presets"].toCompactString());
			}
			ASSERT_EQ(::kill(directPid, SIGKILL), 0);
			int refusedStatus = 0;
			while(::waitpid(directPid, &refusedStatus, 0) == -1 && errno == EINTR) {}
			directPid = -1;
			refused.close();
			fs::remove(directLogs / "VCMI_Client_log.txt");
			RecordProperty("guiTcpRefusalRefresh", "passed");

			// The same unchanged personal profile then joins the real host.
			ASSERT_TRUE(launchDirect(hostAddress, portText));
			ASSERT_TRUE(waitForMarker("LAN mod preview ready for direct join", 0));

			// A compatible guest must not register against a stale open preview.
			// After capacity returns, Refresh must not act as a second Join.
			{
				PreviewGuest openRoom(true);
				network->getContext().restart();
				network->connectToRemote(openRoom, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_TRUE(openRoom.error.empty()) << openRoom.error;
				const auto * open = dynamic_cast<LobbyModSyncPreview *>(openRoom.response.get());
				ASSERT_NE(open, nullptr);
				ASSERT_EQ(open->participantNames.size(), 1U);
				ASSERT_TRUE(open->hasCapacityFor(1));
				const auto capacity = open->humanPlayerSlots;
				openRoom.connection->close();

				JoinGuest holder;
				holder.uuid = "00000000-0000-4000-8000-000000000204";
				holder.playerName = "LAN direct join capacity holder";
				for(std::size_t seat = 2; seat < capacity; ++seat)
					holder.additionalPlayerNames.push_back("LAN direct join seat " + std::to_string(seat));
				const auto releaseHolder = vstd::makeScopeGuard([&]()
				{
					if(holder.connection && !holder.disconnected)
					{
						holder.connection->close();
						network->getContext().restart();
						network->getContext().run_for(std::chrono::milliseconds(500));
					}
				});
				network->getContext().restart();
				network->connectToRemote(holder, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(holder.joined) << holder.error;

				const auto fullOffset = readDirectLog().size();
				ASSERT_TRUE(sendEnter());
				ASSERT_TRUE(waitForMarker("LAN fresh preview requires player review", fullOffset));
				ASSERT_TRUE(waitForMarker("LAN direct auto-join paused by fresh lobby preview", fullOffset));
				ASSERT_TRUE(waitForMarker("LAN mod preview awaiting refresh", fullOffset));
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName), 0);
				ASSERT_EQ(hostPayloadBytes(), payloadBefore);
				ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(directSettings)));
				holder.connection->close();

				bool reopened = false;
				const auto reopenDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
				while(!reopened && std::chrono::steady_clock::now() < reopenDeadline)
				{
					PreviewGuest preview(true);
					network->getContext().restart();
					network->connectToRemote(preview, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_TRUE(preview.error.empty()) << preview.error;
					const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
					ASSERT_NE(room, nullptr);
					reopened = room->participantNames.size() == 1 && room->hasCapacityFor(1);
					preview.connection->close();
				}
				ASSERT_TRUE(reopened);
				const auto reopenedOffset = readDirectLog().size();
				ASSERT_TRUE(sendEnter());
				ASSERT_TRUE(waitForMarker("LAN mod preview ready for direct join", reopenedOffset));
				ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName), 0);
				ASSERT_EQ(readDirectLog().find("LAN direct join confirmed by fresh lobby preview", reopenedOffset), std::string::npos);
				ASSERT_EQ(hostPayloadBytes(), payloadBefore);
				ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(directSettings)));
			}

			fs::rename(liveShare, withdrawn);
			ASSERT_TRUE(sendEnter());
			ASSERT_TRUE(waitForMarker("LAN direct join confirmed by fresh lobby preview", 0));
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName) == 0
				&& std::chrono::steady_clock::now() < deadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
			}
			ASSERT_EQ(std::count(host.observedGuestNames.begin(), host.observedGuestNames.end(), directName), 1);
			ASSERT_EQ(hostPayloadBytes(), payloadBefore);
			ASSERT_EQ(readDirectLog().find("LAN registration preview refresh offered"), std::string::npos);
			fs::rename(withdrawn, liveShare);
			std::ifstream input(directSettings, std::ios::binary);
			const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			ASSERT_FALSE(bytes.empty());
			const JsonNode state(bytes.data(), bytes.size(), "Direct GUI registration retry settings");
			ASSERT_TRUE(state["lanSession"].isNull());
			ASSERT_EQ(state["activePreset"].String(), directOriginal["activePreset"].String());
			ASSERT_EQ(state["presets"].toCompactString(), directOriginal["presets"].toCompactString());
			ASSERT_EQ(::kill(directPid, SIGKILL), 0);
			int childStatus = 0;
			while(::waitpid(directPid, &childStatus, 0) == -1 && errno == EINTR) {}
			directPid = -1;
			bool seatReleased = false;
			const auto seatDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while(!seatReleased && std::chrono::steady_clock::now() < seatDeadline)
			{
				PreviewGuest afterCrash(true);
				network->getContext().restart();
				network->connectToRemote(afterCrash, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(2));
				ASSERT_TRUE(afterCrash.error.empty()) << afterCrash.error;
				const auto * liveRoom = dynamic_cast<LobbyModSyncPreview *>(afterCrash.response.get());
				ASSERT_NE(liveRoom, nullptr);
				seatReleased = liveRoom->participantNames.size() == 1
					&& liveRoom->participantNames.front() == "LAN integration host";
				afterCrash.connection->close();
			}
			ASSERT_TRUE(seatReleased);
			RecordProperty("guiDirectArchiveWithdrawalZeroPayload", "passed");
			RecordProperty("guiDirectCapacityRaceExplicitJoin", "passed");
		}

		// The mixed GUI guest has an unrelated personal gameplay root and submod.
		// They must be disabled for the match and reloaded after the personal restart.
		const std::string guiPrivateRoot = "lan-ci-private";
		const std::string guiPrivateSubmod = guiPrivateRoot + ".units";
		const auto guiPrivatePath = secondUserData / "Mods" / guiPrivateRoot;
		ASSERT_NO_THROW(fs::copy(sharedUserData / "Mods" / cachedRootId, guiPrivatePath, fs::copy_options::recursive));
		const auto privateDefinition = guiPrivatePath / "mod.json";
		const auto privateSubmodDefinition = guiPrivatePath / "Mods" / "units" / "mod.json";
		const auto privateDefinitionHash = ModArchiveDigest::sha256File(privateDefinition);
		const auto privateSubmodHash = ModArchiveDigest::sha256File(privateSubmodDefinition);
		ASSERT_TRUE(privateDefinitionHash);
		ASSERT_TRUE(privateSubmodHash);
		secondOriginal["presets"]["second-personal"]["mods"].Vector().emplace_back(guiPrivateRoot);
		secondOriginal["presets"]["second-personal"]["settings"][guiPrivateRoot]["units"].Bool() = true;
		secondOriginal["presets"]["personal"]["mods"].Vector().emplace_back(guiPrivateRoot);
		secondOriginal["presets"]["personal"]["settings"][guiPrivateRoot]["units"].Bool() = false;
		const std::string secondOriginalBytes = secondOriginal.toCompactString();

		// The default run recovers after a crash and rejoins with the same cache.
		// Fresh-match mode joins directly, without withdrawing the host offer or crashing the guest.
		{
			const auto & freshConfig = secondConfigRoot;
			const auto & freshData = secondDataHome;
			const auto & freshCache = secondCacheHome;
			const auto & freshSettings = secondModSettings;
			const auto & freshUserData = secondUserData;
			ASSERT_TRUE(AtomicModSettings::replace(freshSettings, secondOriginalBytes));
			ASSERT_FALSE(fs::exists(freshUserData / "Mods" / cachedRootId));
			ASSERT_FALSE(fs::exists(freshUserData / "lan-mod-archives"));
			const auto fingerprint = ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives);
			ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));


			std::optional<fs::file_time_type> firstArchiveWriteTime;
			std::string firstRoundGuestName;
			for(bool firstRound : {true, false})
			{
				const auto freshLogs = sandbox / (firstRound ? "fresh-preview-logs" : "repeat-preview-logs");
				ASSERT_TRUE(fs::create_directories(freshLogs));
				fs::remove(secondLogs / "VCMI_Client_log.txt");
				const auto payloadBefore = hostPayloadBytes();
				auto previousRegistrations = host.observedGuestNames.size();
				const auto portText = std::to_string(port);
				// Start with an unpublished required root and refresh after publication.
				const char * shareDirectory = std::getenv("VCMI_LAN_TEST_HOST_SHARE_DIR");
				ASSERT_NE(shareDirectory, nullptr);
				ASSERT_TRUE(cachedRootId == "lan-ci-fixture" || cachedRootId == "lan-ci-extra");
				const fs::path liveShare = fs::path(shareDirectory) / (cachedRootId + ".zip");
				const fs::path withdrawnShare = liveShare.string() + ".withdrawn";
				const auto restoreWithdrawnShare = vstd::makeScopeGuard([&]()
				{
					if(fs::exists(withdrawnShare))
					{
						std::error_code error;
						fs::rename(withdrawnShare, liveShare, error);
						EXPECT_FALSE(error);
					}
				});
				if(firstRound && !freshDownloadMatch)
				{
					ASSERT_TRUE(fs::is_regular_file(liveShare));
					ASSERT_FALSE(fs::exists(withdrawnShare));
					fs::rename(liveShare, withdrawnShare);
				}
				pid_t freshPid = ::fork();
				if(freshPid == 0)
				{
					if(::setpgid(0, 0) != 0)
						::_exit(126);
					::setenv("XDG_CONFIG_HOME", freshConfig.c_str(), 1);
					::setenv("XDG_DATA_HOME", freshData.c_str(), 1);
					::setenv("XDG_CACHE_HOME", freshCache.c_str(), 1);
					::setenv("SDL_AUDIODRIVER", "dummy", 1);
					::execl(executable.c_str(), executable.c_str(), "--nointro", "--autoSkip",
						"--logLocation", freshLogs.c_str(), "--lan-preview-host", hostAddress.c_str(),
						"--lan-preview-port", portText.c_str(), static_cast<char *>(nullptr));
					::_exit(127);
				}
				ASSERT_GT(freshPid, 0);
				const pid_t freshGroup = freshPid;
				const auto stopFresh = vstd::makeScopeGuard([&]()
				{
					if(secondGuiGroup == freshGroup)
						return; // The selected client remains registered for gameplay.
					::kill(-freshGroup, SIGKILL);
					if(freshPid > 0)
					{
						::kill(freshPid, SIGKILL);
						int status = 0;
						while(::waitpid(freshPid, &status, 0) == -1 && errno == EINTR) {}
					}
				});
				const auto sendEnter = [&](const char * key = "Return")
				{
					const auto pidText = std::to_string(freshPid);
					const pid_t inputPid = ::fork();
					if(inputPid == 0)
					{
						::execlp("xdotool", "xdotool", "search", "--all", "--onlyvisible",
							"--pid", pidText.c_str(), "--limit", "1", "windowfocus", "%1",
							"key", "--window", "0", "--clearmodifiers", key, static_cast<char *>(nullptr));
						::_exit(127);
					}
					if(inputPid < 0)
						return false;
					int inputStatus = 0;
					pid_t waited;
					do { waited = ::waitpid(inputPid, &inputStatus, 0); }
					while(waited == -1 && errno == EINTR);
					return waited == inputPid && WIFEXITED(inputStatus) && WEXITSTATUS(inputStatus) == 0;
				};
				bool refreshedBlockedPreview = false;
				bool previewOpened = false;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
				while(std::chrono::steady_clock::now() < deadline)
				{
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(250));
					int status = 0;
					if(::waitpid(freshPid, &status, WNOHANG) == freshPid)
					{
						freshPid = -1;
						break;
					}
					std::ifstream log(freshLogs / "VCMI_Client_log.txt");
					const std::string logText((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
					if(firstRound && !freshDownloadMatch && !refreshedBlockedPreview
						&& logText.find("LAN mod preview awaiting refresh") != std::string::npos)
					{
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						fs::rename(withdrawnShare, liveShare);
						ASSERT_TRUE(sendEnter()) << "Unable to refresh the blocked LAN preview";
						refreshedBlockedPreview = true;
					}
					if(logText.find(firstRound ? "LAN mod preview awaiting explicit archive consent"
						: "LAN mod preview ready with approved cached archives") != std::string::npos)
					{
						previewOpened = true;
						break;
					}
				}
				ASSERT_TRUE(previewOpened) << "GUI guest did not reach the expected first/repeat preview";
				if(firstRound && !freshDownloadMatch)
				{
					ASSERT_TRUE(refreshedBlockedPreview);
					RecordProperty("guiBlockedLobbyRefresh", "passed");
				}
				if(firstRound)
				{
					const auto readFreshPreviewLog = [&]()
					{
						std::ifstream log(freshLogs / "VCMI_Client_log.txt");
						return std::string((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
					};
					const auto waitForPreview = [&](const std::string & marker, std::size_t offset)
					{
						const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
						while(std::chrono::steady_clock::now() < until)
						{
							network->getContext().restart();
							network->getContext().run_for(std::chrono::milliseconds(250));
							const auto output = readFreshPreviewLog();
							if(output.find(marker, offset) != std::string::npos)
								return true;
						}
						return false;
					};
					const auto refreshOffset = readFreshPreviewLog().size();
					if(!freshDownloadMatch)
						fs::rename(liveShare, withdrawnShare);
					ASSERT_TRUE(sendEnter("F5"));
					ASSERT_TRUE(waitForPreview(freshDownloadMatch
						? "LAN mod preview awaiting explicit archive consent"
						: "LAN mod preview awaiting refresh", refreshOffset));
					ASSERT_EQ(hostPayloadBytes(), payloadBefore);
					ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
					ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
					ASSERT_EQ(readFreshPreviewLog().find("LAN archive trust dialog opened", refreshOffset), std::string::npos);
					if(!freshDownloadMatch)
					{
						fs::rename(withdrawnShare, liveShare);
						const auto restoredOffset = readFreshPreviewLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreview("LAN mod preview awaiting explicit archive consent", restoredOffset));
					}
					RecordProperty("guiUnapprovedArchiveManualRefresh", "passed");

					if(!freshDownloadMatch)
					{
						// The player chooses Prepare from a stale offer, not Refresh.
						// Re-query before showing the trust dialog, even before any download.
						fs::rename(liveShare, withdrawnShare);
						const auto stalePrepareOffset = readFreshPreviewLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreview("LAN fresh preview requires player review", stalePrepareOffset));
						ASSERT_TRUE(waitForPreview("LAN archive consent paused by fresh lobby preview", stalePrepareOffset));
						ASSERT_EQ(readFreshPreviewLog().find("LAN archive trust dialog opened", stalePrepareOffset), std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						fs::rename(withdrawnShare, liveShare);
						const auto publishedOffset = readFreshPreviewLog().size();
						ASSERT_TRUE(sendEnter()); // Refresh the blocked preview.
						ASSERT_TRUE(waitForPreview("LAN mod preview awaiting explicit archive consent", publishedOffset));
						RecordProperty("guiStaleArchiveConsentRefresh", "passed");

						// A full room must not silently convert Prepare and Join into Prepare Only.
						PreviewGuest openRoom(true);
						network->getContext().restart();
						network->connectToRemote(openRoom, hostAddress, static_cast<std::uint16_t>(port));
						network->getContext().run_for(std::chrono::seconds(3));
						ASSERT_TRUE(openRoom.error.empty()) << openRoom.error;
						const auto * open = dynamic_cast<LobbyModSyncPreview *>(openRoom.response.get());
						ASSERT_NE(open, nullptr);
						ASSERT_TRUE(open->hasCapacityFor(1));
						const auto occupiedSeats = open->participantNames.size();
						const auto remainingSeats = open->humanPlayerSlots - occupiedSeats;
						openRoom.connection->close();

						JoinGuest holder;
						holder.uuid = "00000000-0000-4000-8000-000000000203";
						holder.playerName = "LAN archive consent late capacity holder";
						for(std::size_t seat = 1; seat < remainingSeats; ++seat)
							holder.additionalPlayerNames.push_back("LAN archive consent late seat " + std::to_string(seat));
						const auto releaseHolder = vstd::makeScopeGuard([&]()
						{
							if(holder.connection && !holder.disconnected)
							{
								holder.connection->close();
								network->getContext().restart();
								network->getContext().run_for(std::chrono::milliseconds(500));
							}
						});
						network->getContext().restart();
						network->connectToRemote(holder, hostAddress, static_cast<std::uint16_t>(port));
						network->getContext().run_for(std::chrono::seconds(4));
						ASSERT_TRUE(holder.joined) << holder.error;
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations + remainingSeats);
						previousRegistrations = host.observedGuestNames.size();

						const auto fullOffset = readFreshPreviewLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreview("LAN fresh preview requires player review", fullOffset));
						ASSERT_TRUE(waitForPreview("LAN archive consent paused by fresh lobby preview", fullOffset));
						ASSERT_NE(readFreshPreviewLog().find("LAN mod preview full; awaiting explicit archive consent", fullOffset), std::string::npos);
						ASSERT_EQ(readFreshPreviewLog().find("LAN archive trust dialog opened", fullOffset), std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(freshSettings)));
						holder.connection->close();

						bool reopened = false;
						const auto reopenDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
						while(!reopened && std::chrono::steady_clock::now() < reopenDeadline)
						{
							PreviewGuest preview(true);
							network->getContext().restart();
							network->connectToRemote(preview, hostAddress, static_cast<std::uint16_t>(port));
							network->getContext().run_for(std::chrono::seconds(2));
							ASSERT_TRUE(preview.error.empty()) << preview.error;
							const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
							ASSERT_NE(room, nullptr);
							reopened = room->participantNames.size() == occupiedSeats && room->hasCapacityFor(1);
							preview.connection->close();
						}
						ASSERT_TRUE(reopened);
						const auto reopenedOffset = readFreshPreviewLog().size();
						ASSERT_TRUE(sendEnter("F5"));
						ASSERT_TRUE(waitForPreview("LAN mod preview awaiting explicit archive consent", reopenedOffset));
						ASSERT_EQ(readFreshPreviewLog().find("LAN archive trust dialog opened", reopenedOffset), std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						RecordProperty("guiArchiveConsentCapacityChangeRequiresReview", "passed");
					}
				}
				const auto idleUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				while(std::chrono::steady_clock::now() < idleUntil)
				{
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(250));
				}
				int status = 0;
				const auto exited = ::waitpid(freshPid, &status, WNOHANG);
				if(exited == freshPid)
					freshPid = -1;
				ASSERT_EQ(exited, 0) << "Fresh GUI guest exited instead of waiting for consent";
				std::ifstream input(freshSettings, std::ios::binary);
				const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
				ASSERT_FALSE(bytes.empty());
				const JsonNode actual(bytes.data(), bytes.size(), "Fresh GUI LAN preview settings");
				EXPECT_TRUE(actual["lanSession"].isNull());
				EXPECT_EQ(actual["activePreset"].String(), secondOriginal["activePreset"].String());
				EXPECT_EQ(actual["presets"].toCompactString(), secondOriginal["presets"].toCompactString());
				EXPECT_EQ(host.observedGuestNames.size(), previousRegistrations);
				EXPECT_FALSE(fs::exists(freshUserData / "Mods" / cachedRootId));
				EXPECT_FALSE(fs::exists(freshCache / "vcmi" / "lan-mod-incoming"));
				EXPECT_EQ(static_cast<bool>(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
					syncedMods->archives.at(cachedRootId).sha256)), !firstRound);
				EXPECT_EQ(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint), !firstRound);
				ASSERT_EQ(hostPayloadBytes(), payloadBefore);

				if(!firstRound)
				{
					const auto readRepeatLog = [&]()
					{
						std::ifstream log(freshLogs / "VCMI_Client_log.txt");
						return std::string((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
					};
					const auto waitForRepeatMarker = [&](const std::string & marker, std::size_t offset)
					{
						const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
						while(std::chrono::steady_clock::now() < until)
						{
							network->getContext().restart();
							network->getContext().run_for(std::chrono::milliseconds(250));
							if(readRepeatLog().find(marker, offset) != std::string::npos)
								return true;
						}
						return false;
					};
					// Withdraw the offer after the approved-cache preview but before Join.
					// No restart, registration or download is allowed until a fresh offer is accepted.
					ASSERT_TRUE(fs::is_regular_file(liveShare));
					ASSERT_FALSE(fs::exists(withdrawnShare));
					const auto cachedBefore = LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
						syncedMods->archives.at(cachedRootId).sha256);
					ASSERT_TRUE(cachedBefore);
					const auto cachedWriteTime = fs::last_write_time(*cachedBefore);
					fs::rename(liveShare, withdrawnShare);
					const auto beforeRejectedJoin = readRepeatLog().size();
					ASSERT_TRUE(sendEnter());
					ASSERT_TRUE(waitForRepeatMarker("LAN fresh preview requires player review", beforeRejectedJoin));
					ASSERT_TRUE(waitForRepeatMarker("LAN prepared archive auto-join paused by fresh lobby preview", beforeRejectedJoin));
					ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
					ASSERT_EQ(hostPayloadBytes(), payloadBefore);
					{
						std::ifstream pausedInput(freshSettings, std::ios::binary);
						const std::string pausedBytes((std::istreambuf_iterator<char>(pausedInput)), std::istreambuf_iterator<char>());
						ASSERT_FALSE(pausedBytes.empty());
						const JsonNode pausedState(pausedBytes.data(), pausedBytes.size(), "Paused approved-cache LAN join");
						ASSERT_TRUE(pausedState["lanSession"].isNull());
						ASSERT_EQ(pausedState["activePreset"].String(), secondOriginal["activePreset"].String());
						ASSERT_EQ(pausedState["presets"].toCompactString(), secondOriginal["presets"].toCompactString());
					}
					const auto cachedAfter = LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
						syncedMods->archives.at(cachedRootId).sha256);
					ASSERT_TRUE(cachedAfter);
					ASSERT_EQ(*cachedAfter, *cachedBefore);
					ASSERT_EQ(fs::last_write_time(*cachedAfter), cachedWriteTime);
					ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));

					fs::rename(withdrawnShare, liveShare);
					const auto beforeRefresh = readRepeatLog().size();
					ASSERT_TRUE(sendEnter()) << "Refresh the withdrawn cached offer";
					ASSERT_TRUE(waitForRepeatMarker("LAN mod preview ready with approved cached archives", beforeRefresh));
					ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
					ASSERT_EQ(hostPayloadBytes(), payloadBefore);
				}

				ASSERT_TRUE(sendEnter()) << "Install xdotool for the isolated GUI acceptance test";
				if(firstRound)
				{
					bool trustDialogOpened = false;
					const auto trustDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
					while(std::chrono::steady_clock::now() < trustDeadline)
					{
						network->getContext().restart();
						network->getContext().run_for(std::chrono::milliseconds(250));
						std::ifstream log(freshLogs / "VCMI_Client_log.txt");
						const std::string logText((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
						if(logText.find("LAN archive trust dialog opened: prepare-and-join") != std::string::npos)
						{
							trustDialogOpened = true;
							break;
						}
					}
					ASSERT_TRUE(trustDialogOpened) << "Prepare shortcut did not open the production trust dialog";
					ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
					ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
						syncedMods->archives.at(cachedRootId).sha256));
					ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);

					ASSERT_EQ(hostPayloadBytes(), payloadBefore);

					if(freshDownloadMatch)
					{
						// Fill the real lobby after the guest saw an open offer, but before
						// consent. Archive-only traffic must not reserve a playing seat.
						const char * mapResource = std::getenv("VCMI_LAN_TEST_START_MAP");
						ASSERT_NE(mapResource, nullptr);
						auto capacityMap = std::make_shared<CMapInfo>();
						ASSERT_NO_THROW(capacityMap->mapInit(mapResource));
						ASSERT_GE(capacityMap->amountOfHumanControllablePlayers, 3U);
						LobbySetMap selectCapacityMap;
						selectCapacityMap.mapInfo = capacityMap;
						host.peer->sendPack(selectCapacityMap);
						network->getContext().restart();
						network->getContext().run_for(std::chrono::milliseconds(500));

						PreviewGuest beforeCapacityRace(true);
						network->getContext().restart();
						network->connectToRemote(beforeCapacityRace, hostAddress, static_cast<std::uint16_t>(port));
						network->getContext().run_for(std::chrono::seconds(3));
						ASSERT_TRUE(beforeCapacityRace.error.empty()) << beforeCapacityRace.error;
						const auto * open = dynamic_cast<LobbyModSyncPreview *>(beforeCapacityRace.response.get());
						ASSERT_NE(open, nullptr);
						ASSERT_EQ(open->humanPlayerSlots, capacityMap->amountOfHumanControllablePlayers);
						ASSERT_EQ(open->participantNames.size(), 1U);
						ASSERT_TRUE(open->acceptingPlayers);
						ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(open->mods, open->archives), fingerprint);
						beforeCapacityRace.connection->close();

						JoinGuest seatHolder;
						seatHolder.uuid = "00000000-0000-4000-8000-000000000097";
						seatHolder.playerName = "LAN temporary capacity holder";
						for(std::size_t seat = 2; seat < open->humanPlayerSlots; ++seat)
							seatHolder.additionalPlayerNames.push_back("LAN temporary seat " + std::to_string(seat));
						const auto releaseSeats = vstd::makeScopeGuard([&]()
						{
							if(seatHolder.connection && !seatHolder.disconnected)
							{
								seatHolder.connection->close();
								network->getContext().restart();
								network->getContext().run_for(std::chrono::milliseconds(500));
							}
						});
						network->getContext().restart();
						network->connectToRemote(seatHolder, hostAddress, static_cast<std::uint16_t>(port));
						network->getContext().run_for(std::chrono::seconds(4));
						ASSERT_TRUE(seatHolder.joined) << seatHolder.error;
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations + open->humanPlayerSlots - 1);
						previousRegistrations = host.observedGuestNames.size();

						PreviewGuest occupiedRoom(true);
						network->getContext().restart();
						network->connectToRemote(occupiedRoom, hostAddress, static_cast<std::uint16_t>(port));
						network->getContext().run_for(std::chrono::seconds(3));
						ASSERT_TRUE(occupiedRoom.error.empty()) << occupiedRoom.error;
						const auto * occupied = dynamic_cast<LobbyModSyncPreview *>(occupiedRoom.response.get());
						ASSERT_NE(occupied, nullptr);
						ASSERT_FALSE(occupied->hasCapacityFor(1));
						ASSERT_EQ(occupied->participantNames.size(), open->humanPlayerSlots);
						ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(occupied->mods, occupied->archives), fingerprint);
						occupiedRoom.connection->close();

						const auto readPreparationLog = [&]()
						{
							std::ifstream log(freshLogs / "VCMI_Client_log.txt");
							return std::string((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
						};
						const auto waitForPreparationMarker = [&](const std::string & marker, std::size_t offset)
						{
							const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
							while(std::chrono::steady_clock::now() < until)
							{
								network->getContext().restart();
								network->getContext().run_for(std::chrono::milliseconds(250));
								if(readPreparationLog().find(marker, offset) != std::string::npos)
									return true;
							}
							return false;
						};
						// Refresh the actual full room before trusting its offer. Preparing
						// archives must remain available, but Join must not reserve a seat.
						const auto beforeDecline = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust declined", beforeDecline));
						const auto beforeFullPreview = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("F5"));
						ASSERT_TRUE(waitForPreparationMarker("LAN mod preview full; awaiting explicit archive consent", beforeFullPreview));
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						const auto beforeFullConsent = readPreparationLog().size();
						ASSERT_TRUE(sendEnter()) << "Prepare must be available in the full room";
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust dialog opened: prepare-only", beforeFullConsent));
						// Keep the full-room preview, but decline the dialog before a seat opens.
						const auto beforeFullDecline = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust declined", beforeFullDecline));
						seatHolder.connection->close();

						bool seatsReleased = false;
						const auto releaseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
						while(!seatsReleased && std::chrono::steady_clock::now() < releaseDeadline)
						{
							PreviewGuest reopenedRoom(true);
							network->getContext().restart();
							network->connectToRemote(reopenedRoom, hostAddress, static_cast<std::uint16_t>(port));
							network->getContext().run_for(std::chrono::seconds(2));
							ASSERT_TRUE(reopenedRoom.error.empty()) << reopenedRoom.error;
							const auto * reopened = dynamic_cast<LobbyModSyncPreview *>(reopenedRoom.response.get());
							ASSERT_NE(reopened, nullptr);
							seatsReleased = reopened->participantNames.size() == 1 && reopened->hasCapacityFor(1);
							reopenedRoom.connection->close();
						}
						ASSERT_TRUE(seatsReleased);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						// The visible room is still full. Prepare refreshes to an open room,
						// but the original action approved preparation only, not a playing seat.
						const auto beforeOpenConsent = readPreparationLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust dialog opened: prepare-only", beforeOpenConsent));
						ASSERT_NE(readPreparationLog().find("LAN mod preview awaiting explicit archive consent", beforeOpenConsent), std::string::npos);
						// Decline the preserved full-room intent. The now-open preview must offer
						// its own explicit Prepare only action, independent of the Join action.
						const auto beforeOpenDecline = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust declined", beforeOpenDecline));
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						const auto beforeExplicitPrepare = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("F6")) << "Open LAN room must offer Prepare only";
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust dialog opened: prepare-only", beforeExplicitPrepare));
						const auto beforeExplicitDecline = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust declined", beforeExplicitDecline));

						// Fill the lobby again, this time keeping it full through the
						// complete prepare-only download and automatic read-only refresh.
						JoinGuest fullPrepareHolder;
						fullPrepareHolder.uuid = "00000000-0000-4000-8000-000000000199";
						fullPrepareHolder.playerName = "LAN prepare-only capacity holder";
						for(std::size_t seat = 2; seat < open->humanPlayerSlots; ++seat)
							fullPrepareHolder.additionalPlayerNames.push_back("LAN prepare-only seat " + std::to_string(seat));
						const auto releasePrepareSeats = vstd::makeScopeGuard([&]()
						{
							if(fullPrepareHolder.connection && !fullPrepareHolder.disconnected)
							{
								fullPrepareHolder.connection->close();
								network->getContext().restart();
								network->getContext().run_for(std::chrono::milliseconds(500));
							}
						});
						network->getContext().restart();
						network->connectToRemote(fullPrepareHolder, hostAddress, static_cast<std::uint16_t>(port));
						network->getContext().run_for(std::chrono::seconds(4));
						ASSERT_TRUE(fullPrepareHolder.joined) << fullPrepareHolder.error;
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations + open->humanPlayerSlots - 1);
						previousRegistrations = host.observedGuestNames.size();

						const auto beforeFullPrepare = readPreparationLog().size();
						ASSERT_TRUE(sendEnter("F5"));
						ASSERT_TRUE(waitForPreparationMarker("LAN mod preview full; awaiting explicit archive consent", beforeFullPrepare));
						const auto beforeFullPrepareConsent = readPreparationLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreparationMarker("LAN archive trust dialog opened: prepare-only", beforeFullPrepareConsent));

						// Stop the archive-only connection while every playing seat is occupied.
						// Retry directly from the retained preview, preserving Prepare only.
						if(cancelHostForPreview)
						{
							const auto downloadHostPid = static_cast<pid_t>(std::stol(cancelHostForPreview));
							ASSERT_GT(downloadHostPid, 1);
							ASSERT_EQ(::kill(downloadHostPid, SIGSTOP), 0);
							{
								const auto resumeDownloadHost = vstd::makeScopeGuard([&]() { ::kill(downloadHostPid, SIGCONT); });
								const auto beforeStop = readPreparationLog().size();
								ASSERT_TRUE(sendEnter());
								ASSERT_TRUE(waitForPreparationMarker("LAN archive stop control available", beforeStop));
								ASSERT_TRUE(sendEnter("F7"));
								ASSERT_TRUE(waitForPreparationMarker("LAN archive download stopped in preview; verified packages retained", beforeStop));
								ASSERT_EQ(readPreparationLog().find("LAN archive preview refresh offered", beforeStop), std::string::npos);
								ASSERT_EQ(hostPayloadBytes(), payloadBefore);
								ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
								ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
								ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
									syncedMods->archives.at(cachedRootId).sha256));
								ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(freshSettings)));
								std::ifstream stoppedInput(freshSettings, std::ios::binary);
								const std::string stoppedBytes((std::istreambuf_iterator<char>(stoppedInput)), std::istreambuf_iterator<char>());
								ASSERT_FALSE(stoppedBytes.empty());
								const JsonNode stoppedState(stoppedBytes.data(), stoppedBytes.size(), "Stopped full-room prepare-only download");
								ASSERT_TRUE(stoppedState["lanSession"].isNull());
								ASSERT_EQ(stoppedState["activePreset"].String(), secondOriginal["activePreset"].String());
								ASSERT_EQ(stoppedState["presets"].toCompactString(), secondOriginal["presets"].toCompactString());
							}
							const auto beforeRetry = readPreparationLog().size();
							ASSERT_TRUE(sendEnter()) << "Prepare only must remain the default action after stopping in a full room";
							ASSERT_TRUE(waitForPreparationMarker("LAN archive consent requesting fresh lobby preview", beforeRetry));
							ASSERT_TRUE(waitForPreparationMarker("LAN archive trust dialog opened: prepare-only", beforeRetry));
							ASSERT_EQ(hostPayloadBytes(), payloadBefore);
							ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
							ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						}
						const auto beforeConsent = readPreparationLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreparationMarker("LAN archives prepared without join approval; waiting for manual join", beforeConsent));
						ASSERT_TRUE(waitForPreparationMarker("LAN prepare-only requesting read-only lobby preview", beforeConsent));
						ASSERT_TRUE(waitForPreparationMarker("LAN mod preview full; awaiting refresh with approved cached archives", beforeConsent));

						const auto pausedLog = readPreparationLog();
						ASSERT_NE(pausedLog.find("LAN verified archives ready for fresh preview", beforeConsent), std::string::npos);
						ASSERT_EQ(pausedLog.find("LAN archive preparation requesting fresh lobby preview", beforeConsent), std::string::npos);
						ASSERT_EQ(pausedLog.find("LAN prepared archives confirmed by fresh lobby preview", beforeConsent), std::string::npos);
						const auto expectedBytes = static_cast<std::uint64_t>(syncedMods->archives.at(cachedRootId).bytes);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore + expectedBytes);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						const auto preparedArchive = LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
							syncedMods->archives.at(cachedRootId).sha256);
						ASSERT_TRUE(preparedArchive);
						const auto preparedWriteTime = fs::last_write_time(*preparedArchive);
						{
							std::ifstream pausedInput(freshSettings, std::ios::binary);
							const std::string pausedBytes((std::istreambuf_iterator<char>(pausedInput)), std::istreambuf_iterator<char>());
							ASSERT_FALSE(pausedBytes.empty());
							const JsonNode pausedState(pausedBytes.data(), pausedBytes.size(), "Prepare-only approval after capacity changed");
							ASSERT_TRUE(pausedState["lanSession"].isNull());
							ASSERT_EQ(pausedState["activePreset"].String(), secondOriginal["activePreset"].String());
							ASSERT_EQ(pausedState["presets"].toCompactString(), secondOriginal["presets"].toCompactString());
						}

						// Release the occupied seats and refresh the full-room preview.
						// This must not register the prepared guest or mount the cached mod.
						fullPrepareHolder.connection->close();
						bool prepareSeatsReleased = false;
						const auto prepareReleaseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
						while(!prepareSeatsReleased && std::chrono::steady_clock::now() < prepareReleaseDeadline)
						{
							PreviewGuest reopenedRoom(true);
							network->getContext().restart();
							network->connectToRemote(reopenedRoom, hostAddress, static_cast<std::uint16_t>(port));
							network->getContext().run_for(std::chrono::seconds(2));
							ASSERT_TRUE(reopenedRoom.error.empty()) << reopenedRoom.error;
							const auto * reopened = dynamic_cast<LobbyModSyncPreview *>(reopenedRoom.response.get());
							ASSERT_NE(reopened, nullptr);
							prepareSeatsReleased = reopened->participantNames.size() == 1 && reopened->hasCapacityFor(1);
							reopenedRoom.connection->close();
						}
						ASSERT_TRUE(prepareSeatsReleased);
						const auto beforeCapacityRefresh = readPreparationLog().size();
						ASSERT_TRUE(sendEnter()) << "Refresh is the default action in a full prepared room";
						ASSERT_TRUE(waitForPreparationMarker("LAN mod preview ready with approved cached archives", beforeCapacityRefresh));
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore + expectedBytes);
						RecordProperty("guiFullRoomPrepareOnlyRefresh", "passed");
						if(cancelHostForPreview)
							RecordProperty("guiFullRoomStoppedPrepareOnlyRetry", "passed");

						// Joining still requires a second explicit action, without fetching or
						// approving the cached ZIP again.
						ASSERT_EQ(readPreparationLog().find("LAN archive preparation requesting fresh lobby preview", beforeConsent), std::string::npos);
						ASSERT_EQ(readPreparationLog().find("LAN archive trust dialog opened", beforeConsent), std::string::npos);
						ASSERT_EQ(fs::last_write_time(*preparedArchive), preparedWriteTime);
						const auto beforeManualJoin = readPreparationLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForPreparationMarker("LAN approved cached join requesting fresh lobby preview", beforeManualJoin));
						RecordProperty("guiFreshArchiveCapacityChangedBeforeConsent", "passed");
						RecordProperty("guiFreshArchiveCapacityPauseManualJoin", "passed");
					}
					else
					{
						// Declining the first trust dialog must leave the existing preview
						// usable, with no transfer, registration or temporary preset.
						const auto trustLog = [&]()
						{
							std::ifstream log(freshLogs / "VCMI_Client_log.txt");
							return std::string((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
						};
						const auto waitForTrustMarker = [&](const std::string & marker, std::size_t offset)
						{
							const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
							while(std::chrono::steady_clock::now() < until)
							{
								network->getContext().restart();
								network->getContext().run_for(std::chrono::milliseconds(250));
								if(trustLog().find(marker, offset) != std::string::npos)
									return true;
							}
							return false;
						};
						const auto beforeDecline = trustLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust declined", beforeDecline));
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
							syncedMods->archives.at(cachedRootId).sha256));
						ASSERT_FALSE(fs::exists(freshCache / "vcmi" / "lan-mod-incoming"));
						{
							std::ifstream declinedInput(freshSettings, std::ios::binary);
							const std::string declinedBytes((std::istreambuf_iterator<char>(declinedInput)), std::istreambuf_iterator<char>());
							ASSERT_FALSE(declinedBytes.empty());
							const JsonNode declinedState(declinedBytes.data(), declinedBytes.size(), "Declined LAN archive trust");
							ASSERT_TRUE(declinedState["lanSession"].isNull());
							ASSERT_EQ(declinedState["activePreset"].String(), secondOriginal["activePreset"].String());
							ASSERT_EQ(declinedState["presets"].toCompactString(), secondOriginal["presets"].toCompactString());
						}
						const auto beforeRetry = trustLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-and-join", beforeRetry));
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						RecordProperty("guiArchiveTrustDeclineThenRetry", "passed");

						// Stall the isolated host before accepting consent so the real Stop
						// control can be activated deterministically before any ZIP bytes arrive.
						if(cancelHostForPreview)
						{
							const auto downloadHostPid = static_cast<pid_t>(std::stol(cancelHostForPreview));
							ASSERT_GT(downloadHostPid, 1);
							ASSERT_EQ(::kill(downloadHostPid, SIGSTOP), 0);
							{
								const auto resumeDownloadHost = vstd::makeScopeGuard([&]() { ::kill(downloadHostPid, SIGCONT); });
								const auto beforeStop = trustLog().size();
								ASSERT_TRUE(sendEnter());
								ASSERT_TRUE(waitForTrustMarker("LAN archive stop control available", beforeStop));
								ASSERT_TRUE(sendEnter("F7"));
								ASSERT_TRUE(waitForTrustMarker("LAN archive download stopped in preview; verified packages retained", beforeStop));
								ASSERT_EQ(trustLog().find("LAN archive preview refresh offered", beforeStop), std::string::npos);
								ASSERT_EQ(hostPayloadBytes(), payloadBefore);
								ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
								ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
								ASSERT_FALSE(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
									syncedMods->archives.at(cachedRootId).sha256));
								ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(freshSettings)));
								std::ifstream stoppedInput(freshSettings, std::ios::binary);
								const std::string stoppedBytes((std::istreambuf_iterator<char>(stoppedInput)), std::istreambuf_iterator<char>());
								ASSERT_FALSE(stoppedBytes.empty());
								const JsonNode stoppedState(stoppedBytes.data(), stoppedBytes.size(), "Stopped GUI LAN download");
								ASSERT_TRUE(stoppedState["lanSession"].isNull());
								ASSERT_EQ(stoppedState["activePreset"].String(), secondOriginal["activePreset"].String());
								ASSERT_EQ(stoppedState["presets"].toCompactString(), secondOriginal["presets"].toCompactString());
							}

							// A separate Prepare only action in an open room must remain explicit
							// after stopping. Enter must not switch it to Prepare & join.
							const auto beforePrepareOnly = trustLog().size();
							ASSERT_TRUE(sendEnter("F6"));
							ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-only", beforePrepareOnly));
							ASSERT_EQ(::kill(downloadHostPid, SIGSTOP), 0);
							{
								const auto resumeDownloadHost = vstd::makeScopeGuard([&]() { ::kill(downloadHostPid, SIGCONT); });
								const auto beforeStopPrepareOnly = trustLog().size();
								ASSERT_TRUE(sendEnter());
								ASSERT_TRUE(waitForTrustMarker("LAN archive stop control available", beforeStopPrepareOnly));
								ASSERT_TRUE(sendEnter("F7"));
								ASSERT_TRUE(waitForTrustMarker("LAN archive download stopped in preview; verified packages retained", beforeStopPrepareOnly));
							}
							const auto beforePrepareOnlyRetry = trustLog().size();
							ASSERT_TRUE(sendEnter());
							ASSERT_TRUE(sendEnter("F6"));
							ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-only", beforePrepareOnlyRetry));
							ASSERT_EQ(trustLog().find("LAN archive trust dialog opened: prepare-and-join", beforePrepareOnlyRetry), std::string::npos);
							ASSERT_EQ(hostPayloadBytes(), payloadBefore);
							ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
							ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
							ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(freshSettings)));
							const auto beforePrepareOnlyDecline = trustLog().size();
							ASSERT_TRUE(sendEnter("Escape"));
							ASSERT_TRUE(waitForTrustMarker("LAN archive trust declined", beforePrepareOnlyDecline));

							const auto beforeStopRefresh = trustLog().size();
							ASSERT_TRUE(sendEnter("F5"));
							ASSERT_TRUE(waitForTrustMarker("LAN mod preview awaiting explicit archive consent", beforeStopRefresh));
							ASSERT_EQ(hostPayloadBytes(), payloadBefore);
							ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
							const auto beforeStopRetry = trustLog().size();
							ASSERT_TRUE(sendEnter());
							ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-and-join", beforeStopRetry));
							ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
							RecordProperty("guiStoppedArchivePreviewRetry", "passed");
						}

						// Withdraw the disposable host share between consent and the
						// first archive request. The real server must deny the stale
						// request. Restore the share, refresh via the GUI, and require
						// a new consent before the normal first-download scenario.
						ASSERT_TRUE(fs::is_regular_file(liveShare));
						ASSERT_FALSE(fs::exists(withdrawnShare));
						const auto waitForLogAfter = [&](const std::string & marker, std::size_t offset)
						{
							const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
							while(std::chrono::steady_clock::now() < until)
							{
								network->getContext().restart();
								network->getContext().run_for(std::chrono::milliseconds(250));
								std::ifstream log(freshLogs / "VCMI_Client_log.txt");
								const std::string contents((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
								if(contents.find(marker, offset) != std::string::npos)
									return contents.size();
							}
							return std::string::npos;
						};
						// Retry a failed prepare-only attempt without granting permission to join.
						const auto beforePrepareFailure = trustLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust declined", beforePrepareFailure));
						ASSERT_TRUE(sendEnter("F6"));
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-only", beforePrepareFailure));
						fs::rename(liveShare, withdrawnShare);
						ASSERT_TRUE(sendEnter());
						const auto failedPrepareAt = waitForLogAfter("LAN archive preview refresh offered", beforePrepareFailure);
						ASSERT_NE(failedPrepareAt, std::string::npos);
						fs::rename(withdrawnShare, liveShare);
						ASSERT_TRUE(sendEnter());
						const auto retryPrepareAt = waitForLogAfter("LAN archive trust dialog opened: prepare-only", failedPrepareAt);
						ASSERT_NE(retryPrepareAt, std::string::npos);
						ASSERT_EQ(trustLog().find("LAN archive trust dialog opened: prepare-and-join", failedPrepareAt), std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(freshSettings)));
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust declined", retryPrepareAt));
						// Declining the renewed consent must leave Prepare only explicit.
						const auto beforeManualRetry = trustLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(sendEnter("F6"));
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-only", beforeManualRetry));
						ASSERT_EQ(trustLog().find("LAN archive trust dialog opened: prepare-and-join", beforeManualRetry), std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						ASSERT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(freshSettings)));
						const auto beforeManualDecline = trustLog().size();
						ASSERT_TRUE(sendEnter("Escape"));
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust declined", beforeManualDecline));
						const auto beforeExplicitRefresh = trustLog().size();
						ASSERT_TRUE(sendEnter("F5"));
						ASSERT_TRUE(waitForTrustMarker("LAN mod preview awaiting explicit archive consent", beforeExplicitRefresh));
						const auto beforeJoinFailure = trustLog().size();
						ASSERT_TRUE(sendEnter());
						ASSERT_TRUE(waitForTrustMarker("LAN archive trust dialog opened: prepare-and-join", beforeJoinFailure));
						fs::rename(liveShare, withdrawnShare);
						ASSERT_TRUE(sendEnter()) << "Unable to accept the first trust dialog";
						const auto failedAt = waitForLogAfter("LAN archive preview refresh offered", beforeJoinFailure);
						ASSERT_NE(failedAt, std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations);
						fs::rename(withdrawnShare, liveShare);

						ASSERT_TRUE(sendEnter()) << "Unable to refresh the stale host preview";
						const auto refreshedAt = waitForLogAfter("LAN mod preview awaiting explicit archive consent", failedAt);
						ASSERT_NE(refreshedAt, std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_FALSE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
						ASSERT_NE(waitForLogAfter("LAN archive trust dialog opened: prepare-and-join", failedAt), std::string::npos);
						ASSERT_EQ(hostPayloadBytes(), payloadBefore);
						ASSERT_TRUE(sendEnter()) << "Unable to accept the refreshed trust dialog";
						RecordProperty("guiArchiveOfferRefresh", "passed");
					}
				}
				bool freshJoined = false;
				bool originalProcessExited = false;
				const auto joinDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
				while(std::chrono::steady_clock::now() < joinDeadline)
				{
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(250));
					if(freshPid > 0)
					{
						int childStatus = 0;
						if(::waitpid(freshPid, &childStatus, WNOHANG) == freshPid)
						{
							freshPid = -1;
							ASSERT_TRUE(WIFEXITED(childStatus));
							ASSERT_EQ(WEXITSTATUS(childStatus), 0);
							originalProcessExited = true;
						}
					}
					if(originalProcessExited && host.observedGuestNames.size() > previousRegistrations)
					{
						freshJoined = true;
						break;
					}
				}
				ASSERT_TRUE(freshJoined) << "GUI guest did not restart and register with the live host";
				if(firstRound)
				{
					std::ifstream preparedLog(freshLogs / "VCMI_Client_log.txt");
					const std::string preparedOutput((std::istreambuf_iterator<char>(preparedLog)), std::istreambuf_iterator<char>());
					const auto ready = preparedOutput.find("LAN verified archives ready for fresh preview");
					ASSERT_NE(ready, std::string::npos) << "Verified archives must leave the preview ready for manual Join";
					const auto requested = preparedOutput.find(freshDownloadMatch
						? "LAN approved cached join requesting fresh lobby preview"
						: "LAN archive preparation requesting fresh lobby preview", ready);
					ASSERT_NE(requested, std::string::npos);
					ASSERT_NE(preparedOutput.find("LAN prepared archives confirmed by fresh lobby preview", requested), std::string::npos)
						<< "Downloaded archives must be rechecked against the live lobby before relaunch";
					RecordProperty("guiPreparedArchivesFreshPreview", "passed");
				}
				else
				{
					std::ifstream cachedLog(freshLogs / "VCMI_Client_log.txt");
					const std::string cachedOutput((std::istreambuf_iterator<char>(cachedLog)), std::istreambuf_iterator<char>());
					const auto requested = cachedOutput.rfind("LAN approved cached join requesting fresh lobby preview");
					ASSERT_NE(requested, std::string::npos);
					ASSERT_NE(cachedOutput.find("LAN prepared archives confirmed by fresh lobby preview", requested), std::string::npos)
						<< "An approved cache hit must confirm the live offer before relaunch";
					RecordProperty("guiApprovedCachedFreshPreview", "passed");
				}
				ASSERT_EQ(host.observedGuestNames.size(), previousRegistrations + 1);
				const auto registeredName = host.observedGuestNames.back();
				ASSERT_FALSE(registeredName.empty());
				ASSERT_NE(registeredName, "LAN integration host");
				if(firstRound)
					firstRoundGuestName = registeredName;
				else
					ASSERT_EQ(registeredName, firstRoundGuestName);

				// Registration history alone does not establish a live, unique seat.
				PreviewGuest joinedRoom(true);
				network->getContext().restart();
				network->connectToRemote(joinedRoom, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(joinedRoom.error.empty()) << joinedRoom.error;
				const auto * liveGuest = dynamic_cast<LobbyModSyncPreview *>(joinedRoom.response.get());
				ASSERT_NE(liveGuest, nullptr);
				ASSERT_EQ(liveGuest->participantNames.size(), 2U);
				ASSERT_EQ(std::count(liveGuest->participantNames.begin(), liveGuest->participantNames.end(), registeredName), 1);
				ASSERT_EQ(std::count(liveGuest->participantNames.begin(), liveGuest->participantNames.end(), "LAN integration host"), 1);
				joinedRoom.connection->close();
				const auto expectedPayload = firstRound ? static_cast<std::uint64_t>(syncedMods->archives.at(cachedRootId).bytes) : 0U;
				ASSERT_EQ(hostPayloadBytes(), payloadBefore + expectedPayload)
					<< "First join must transfer exactly the missing archive; repeat must transfer zero bytes";
				ASSERT_TRUE(LanModArchiveCache::hasApprovedHostOffer(freshUserData, fingerprint));
				ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
					syncedMods->archives.at(cachedRootId).sha256));
				ASSERT_FALSE(fs::exists(freshUserData / "Mods" / cachedRootId));
				std::ifstream joinedInput(freshSettings, std::ios::binary);
				const std::string joinedBytes((std::istreambuf_iterator<char>(joinedInput)), std::istreambuf_iterator<char>());
				ASSERT_FALSE(joinedBytes.empty());
				const JsonNode joinedState(joinedBytes.data(), joinedBytes.size(), "Fresh GUI joined settings");
				EXPECT_EQ(joinedState["activePreset"].String(), LanModSessionState::temporaryPresetName());
				const auto & joinedMods = joinedState["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector();
				EXPECT_NE(std::find(joinedMods.begin(), joinedMods.end(), JsonNode(requiredMod)), joinedMods.end());
				EXPECT_EQ(std::find(joinedMods.begin(), joinedMods.end(), JsonNode(guiPrivateRoot)), joinedMods.end());
				EXPECT_TRUE(joinedState["presets"][LanModSessionState::temporaryPresetName()]["settings"][cachedRootId][cachedSubmodSetting].Bool());
				EXPECT_TRUE(joinedState["lanSession"]["relaunchToken"].isNull());

				const auto verifiedArchive = LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
					syncedMods->archives.at(cachedRootId).sha256);
				ASSERT_TRUE(verifiedArchive);
				if(!firstRound || freshDownloadMatch)
				{
					if(!firstRound)
					{
						ASSERT_TRUE(firstArchiveWriteTime.has_value());
						EXPECT_EQ(fs::last_write_time(*verifiedArchive), *firstArchiveWriteTime);
					}
					else
						RecordProperty("guiFreshArchivePayload", "passed");
					secondGuiGuestName = registeredName;
					ASSERT_NE(secondGuiGuestName, guiGuestName);
					guiArchivePayloadAfterJoin = hostPayloadBytes();
					guiArchiveWriteTimeAfterJoin = fs::last_write_time(*verifiedArchive);
					secondGuiGroup = freshGroup;
					break;
				}
				firstArchiveWriteTime = fs::last_write_time(*verifiedArchive);

				// Release the seat, then let an ordinary startup recover this exact profile.
				ASSERT_EQ(::kill(-freshGroup, SIGKILL), 0);
				const pid_t recoveredPid = ::fork();
				if(recoveredPid == 0)
				{
					::setenv("XDG_CONFIG_HOME", freshConfig.c_str(), 1);
					::setenv("XDG_DATA_HOME", freshData.c_str(), 1);
					::setenv("XDG_CACHE_HOME", freshCache.c_str(), 1);
					::setenv("SDL_AUDIODRIVER", "dummy", 1);
					::execl(executable.c_str(), executable.c_str(), "--nointro",
						"--logLocation", freshLogs.c_str(), static_cast<char *>(nullptr));
					::_exit(127);
				}
				ASSERT_GT(recoveredPid, 0);
				const auto stopRecovered = vstd::makeScopeGuard([&]()
				{
					::kill(recoveredPid, SIGKILL);
					int childStatus = 0;
					while(::waitpid(recoveredPid, &childStatus, 0) == -1 && errno == EINTR) {}
				});
				bool freshRestored = false;
				const auto restoreDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
				while(std::chrono::steady_clock::now() < restoreDeadline)
				{
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(250));
					std::ifstream recoveredInput(freshSettings, std::ios::binary);
					const std::string recoveredBytes((std::istreambuf_iterator<char>(recoveredInput)), std::istreambuf_iterator<char>());
					if(recoveredBytes.empty())
						continue;
					const JsonNode recovered(recoveredBytes.data(), recoveredBytes.size(), "Fresh GUI recovered settings");
					freshRestored = recovered["lanSession"].isNull()
						&& recovered["activePreset"].String() == secondOriginal["activePreset"].String()
						&& recovered["presets"].toCompactString() == secondOriginal["presets"].toCompactString();
					if(freshRestored)
						break;
				}
				ASSERT_TRUE(freshRestored) << "GUI profile did not recover its personal preset";
				// Wait for the independent host to remove the crashed connection before
				// reusing this identity and its persistent archive in the next round.
				bool seatReleased = false;
				const auto seatDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
				while(!seatReleased && std::chrono::steady_clock::now() < seatDeadline)
				{
					PreviewGuest afterCrash(true);
					network->getContext().restart();
					network->connectToRemote(afterCrash, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_TRUE(afterCrash.error.empty()) << afterCrash.error;
					const auto * liveRoom = dynamic_cast<LobbyModSyncPreview *>(afterCrash.response.get());
					ASSERT_NE(liveRoom, nullptr);
					seatReleased = liveRoom->participantNames.size() == 1
						&& liveRoom->participantNames.front() == "LAN integration host";
					afterCrash.connection->close();
				}
				ASSERT_TRUE(seatReleased) << "Crashed GUI guest still occupies a production lobby seat";
				EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(freshUserData, cachedRootId,
					syncedMods->archives.at(cachedRootId).sha256));
				EXPECT_FALSE(fs::exists(freshUserData / "Mods" / cachedRootId));
			}
			if(!freshDownloadMatch)
				RecordProperty("guiFirstAndRepeatArchivePayload", "passed");
		}


		const auto installedPayloadBefore = hostPayloadBytes();
		auto installedRegistrationsBefore = host.observedGuestNames.size();
		const auto previewPort = std::to_string(port);
		pid_t guiPid = ::fork();
		if(guiPid == 0)
		{
			if(::setpgid(0, 0) != 0)
				::_exit(126);
			::setenv("XDG_CONFIG_HOME", configRoot.c_str(), 1);
			::setenv("XDG_DATA_HOME", firstDataHome.c_str(), 1);
			::setenv("XDG_CACHE_HOME", firstCacheHome.c_str(), 1);
			::setenv("SDL_AUDIODRIVER", "dummy", 1);
			if(freshInstalledJoin)
				::execl(executable.c_str(), executable.c_str(), "--nointro", "--autoSkip",
					"--logLocation", sandbox.c_str(), "--lan-preview-host", hostAddress.c_str(),
					"--lan-preview-port", previewPort.c_str(), static_cast<char *>(nullptr));
			else
				::execl(executable.c_str(), executable.c_str(), "--nointro", "--autoSkip",
					"--logLocation", sandbox.c_str(), "--lan-relaunch-token", token.c_str(),
					static_cast<char *>(nullptr));
			::_exit(127);
		}
		ASSERT_GT(guiPid, 0);
		const pid_t guiGroup = guiPid;
		const auto stopClient = vstd::makeScopeGuard([&]()
		{
			// The restored client inherits the original process group.
			::kill(-guiGroup, SIGKILL);
			if(guiPid > 0)
			{
				::kill(guiPid, SIGKILL);
				int status = 0;
				while(::waitpid(guiPid, &status, 0) == -1 && errno == EINTR) {}
				guiPid = -1;
			}
		});
		if(freshInstalledJoin)
		{
			// Observe the real installed-only preview before sending a single Join action.
			bool previewReady = false;
			const auto previewDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
			while(std::chrono::steady_clock::now() < previewDeadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				int childStatus = 0;
				if(::waitpid(guiPid, &childStatus, WNOHANG) == guiPid)
				{
					guiPid = -1;
					break;
				}
				std::ifstream log(sandbox / "VCMI_Client_log.txt");
				const std::string output((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
				if(output.find("LAN mod preview ready with installed mods only") != std::string::npos)
				{
					previewReady = true;
					break;
				}
			}
			ASSERT_TRUE(previewReady) << "Installed-only GUI did not reach the normal Join action";
			std::ifstream input(modSettings, std::ios::binary);
			const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			ASSERT_FALSE(bytes.empty());
			const JsonNode beforeJoin(bytes.data(), bytes.size(), "Installed-only GUI preview settings");
			ASSERT_TRUE(beforeJoin["lanSession"].isNull());
			ASSERT_EQ(beforeJoin["activePreset"].String(), original["activePreset"].String());
			ASSERT_EQ(beforeJoin["presets"].toCompactString(), original["presets"].toCompactString());
			ASSERT_EQ(host.observedGuestNames.size(), installedRegistrationsBefore);
			ASSERT_EQ(hostPayloadBytes(), installedPayloadBefore);
			const auto sendInstalledJoin = [&](const char * key = "Return")
			{
				const auto pidText = std::to_string(guiPid);
				const pid_t inputPid = ::fork();
				if(inputPid == 0)
				{
					::execlp("xdotool", "xdotool", "search", "--all", "--onlyvisible",
						"--pid", pidText.c_str(), "--limit", "1", "windowfocus", "%1",
						"key", "--window", "0", "--clearmodifiers", key, static_cast<char *>(nullptr));
					::_exit(127);
				}
				if(inputPid < 0)
					return false;
				int inputStatus = 0;
				pid_t waited;
				do { waited = ::waitpid(inputPid, &inputStatus, 0); } while(waited == -1 && errno == EINTR);
				return waited == inputPid && WIFEXITED(inputStatus) && WEXITSTATUS(inputStatus) == 0;
			};
			const auto readInstalledLog = [&]()
			{
				std::ifstream log(sandbox / "VCMI_Client_log.txt");
				return std::string((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
			};
			// A ready preview must be refreshable without using Join as a probe.
			// The production F5 action must query the live host and leave this
			// guest's preset and registration untouched.
			const auto refreshOffset = readInstalledLog().size();
			ASSERT_TRUE(sendInstalledJoin("F5"));
			bool refreshedReady = false;
			const auto refreshDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
			while(std::chrono::steady_clock::now() < refreshDeadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				int childStatus = 0;
				if(::waitpid(guiPid, &childStatus, WNOHANG) == guiPid)
				{
					guiPid = -1;
					break;
				}
				const auto output = readInstalledLog();
				const auto requested = output.find("Refreshing LAN lobby preview", refreshOffset);
				if(requested != std::string::npos
					&& output.find("LAN mod preview ready with installed mods only", requested) != std::string::npos)
				{
					refreshedReady = true;
					break;
				}
			}
			ASSERT_TRUE(refreshedReady) << "F5 did not refresh a joinable LAN preview";
			std::ifstream refreshedInput(modSettings, std::ios::binary);
			const std::string refreshedBytes((std::istreambuf_iterator<char>(refreshedInput)), std::istreambuf_iterator<char>());
			ASSERT_EQ(refreshedBytes, bytes);
			ASSERT_EQ(host.observedGuestNames.size(), installedRegistrationsBefore);
			ASSERT_EQ(hostPayloadBytes(), installedPayloadBefore);
			ASSERT_FALSE(fs::exists(firstDataHome / "vcmi" / "lan-mod-archives"));
			RecordProperty("guiInstalledOnlyManualRefresh", "passed");

			if(!freshDownloadMatch)
			{
				// The second graphical guest is already connected. Fill the
				// remaining seats after the installed-only preview was opened.
				PreviewGuest openRoom(true);
				network->getContext().restart();
				network->connectToRemote(openRoom, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(3));
				ASSERT_TRUE(openRoom.error.empty()) << openRoom.error;
				const auto * open = dynamic_cast<LobbyModSyncPreview *>(openRoom.response.get());
				ASSERT_NE(open, nullptr);
				ASSERT_EQ(open->participantNames.size(), 2U);
				ASSERT_TRUE(open->hasCapacityFor(1));
				const auto remainingSeats = open->humanPlayerSlots - open->participantNames.size();
				openRoom.connection->close();

				JoinGuest holder;
				holder.uuid = "00000000-0000-4000-8000-000000000202";
				holder.playerName = "LAN installed-only late capacity holder";
				for(std::size_t seat = 1; seat < remainingSeats; ++seat)
					holder.additionalPlayerNames.push_back("LAN installed-only late seat " + std::to_string(seat));
				const auto releaseHolder = vstd::makeScopeGuard([&]()
				{
					if(holder.connection && !holder.disconnected)
					{
						holder.connection->close();
						network->getContext().restart();
						network->getContext().run_for(std::chrono::milliseconds(500));
					}
				});
				network->getContext().restart();
				network->connectToRemote(holder, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(holder.joined) << holder.error;
				ASSERT_EQ(host.observedGuestNames.size(), installedRegistrationsBefore + remainingSeats);
				installedRegistrationsBefore = host.observedGuestNames.size();

				const auto waitForInstalledMarker = [&](const std::string & marker, std::size_t offset)
				{
					const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(40);
					while(std::chrono::steady_clock::now() < until)
					{
						network->getContext().restart();
						network->getContext().run_for(std::chrono::milliseconds(250));
						if(readInstalledLog().find(marker, offset) != std::string::npos)
							return true;
					}
					return false;
				};
				const auto assertPersonalUnchanged = [&]()
				{
					std::ifstream current(modSettings, std::ios::binary);
					const std::string currentBytes((std::istreambuf_iterator<char>(current)), std::istreambuf_iterator<char>());
					EXPECT_EQ(currentBytes, bytes);
					EXPECT_FALSE(fs::exists(LanModRecoveryJournal::pathForSettings(modSettings)));
					EXPECT_EQ(host.observedGuestNames.size(), installedRegistrationsBefore);
					EXPECT_EQ(hostPayloadBytes(), installedPayloadBefore);
				};

				const auto beforeBlockedJoin = readInstalledLog().size();
				ASSERT_TRUE(sendInstalledJoin());
				ASSERT_TRUE(waitForInstalledMarker("LAN fresh preview requires player review", beforeBlockedJoin));
				ASSERT_TRUE(waitForInstalledMarker("LAN installed-only auto-join paused by fresh lobby preview", beforeBlockedJoin));
				ASSERT_NE(readInstalledLog().find("LAN mod preview full; installed mods ready when seats are available", beforeBlockedJoin), std::string::npos);
				assertPersonalUnchanged();
				holder.connection->close();

				bool reopened = false;
				const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
				while(!reopened && std::chrono::steady_clock::now() < until)
				{
					PreviewGuest preview(true);
					network->getContext().restart();
					network->connectToRemote(preview, hostAddress, static_cast<std::uint16_t>(port));
					network->getContext().run_for(std::chrono::seconds(2));
					ASSERT_TRUE(preview.error.empty()) << preview.error;
					const auto * room = dynamic_cast<LobbyModSyncPreview *>(preview.response.get());
					ASSERT_NE(room, nullptr);
					reopened = room->participantNames.size() == 2 && room->hasCapacityFor(1);
					preview.connection->close();
				}
				ASSERT_TRUE(reopened);
				const auto beforeOpen = readInstalledLog().size();
				ASSERT_TRUE(sendInstalledJoin("F5"));
				ASSERT_TRUE(waitForInstalledMarker("LAN mod preview ready with installed mods only", beforeOpen));
				assertPersonalUnchanged();
				// Continue the existing explicit Join, gameplay and personal
				// restoration below with this same guest and profile.
			}
			fs::path installedLiveShare;
			fs::path withdrawnInstalledShare;
			const auto restoreInstalledShare = vstd::makeScopeGuard([&]()
			{
				if(!withdrawnInstalledShare.empty() && fs::exists(withdrawnInstalledShare))
				{
					std::error_code error;
					fs::rename(withdrawnInstalledShare, installedLiveShare, error);
					EXPECT_FALSE(error);
				}
			});
			if(!freshDownloadMatch)
			{
				// Installed-only approval binds gameplay, not archive publication.
				// Keep the share withdrawn through the real GUI restart and registration.
				const char * shareDirectory = std::getenv("VCMI_LAN_TEST_HOST_SHARE_DIR");
				ASSERT_NE(shareDirectory, nullptr);
				installedLiveShare = fs::path(shareDirectory) / (cachedRootId + ".zip");
				withdrawnInstalledShare = installedLiveShare.string() + ".installed-withdrawn";
				ASSERT_TRUE(fs::is_regular_file(installedLiveShare));
				ASSERT_FALSE(fs::exists(withdrawnInstalledShare));
				ASSERT_TRUE(syncedMods->archives.contains(cachedRootId));
				fs::rename(installedLiveShare, withdrawnInstalledShare);

				PreviewGuest withdrawnPreview(true);
				network->getContext().restart();
				network->connectToRemote(withdrawnPreview, hostAddress, static_cast<std::uint16_t>(port));
				network->getContext().run_for(std::chrono::seconds(4));
				ASSERT_TRUE(withdrawnPreview.error.empty()) << withdrawnPreview.error;
				const auto * liveOffer = dynamic_cast<LobbyModSyncPreview *>(withdrawnPreview.response.get());
				ASSERT_NE(liveOffer, nullptr);
				EXPECT_FALSE(liveOffer->archives.contains(cachedRootId));
				EXPECT_EQ(ModVerificationInfo::fingerprintHostMods(liveOffer->mods),
					ModVerificationInfo::fingerprintHostMods(syncedMods->mods));
				EXPECT_NE(ModVerificationInfo::fingerprintLanHostOffer(liveOffer->mods, liveOffer->archives),
					ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives));
				ASSERT_TRUE(withdrawnPreview.connection);
				withdrawnPreview.connection->close();

				std::ifstream current(modSettings, std::ios::binary);
				const std::string currentBytes((std::istreambuf_iterator<char>(current)), std::istreambuf_iterator<char>());
				ASSERT_EQ(currentBytes, bytes);
				ASSERT_EQ(host.observedGuestNames.size(), installedRegistrationsBefore);
				ASSERT_EQ(hostPayloadBytes(), installedPayloadBefore);
			}
			const auto finalJoinOffset = readInstalledLog().size();
			ASSERT_TRUE(sendInstalledJoin());
			bool initialExited = false;
			const auto joinDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
			while(std::chrono::steady_clock::now() < joinDeadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(250));
				int childStatus = 0;
				if(guiPid > 0 && ::waitpid(guiPid, &childStatus, WNOHANG) == guiPid)
				{
					guiPid = -1;
					ASSERT_TRUE(WIFEXITED(childStatus) && WEXITSTATUS(childStatus) == 0);
					initialExited = true;
				}
				if(initialExited && host.observedGuestNames.size() > installedRegistrationsBefore)
					break;
			}
			ASSERT_TRUE(initialExited) << "Installed-only Join did not initiate a controlled relaunch";
			std::ifstream installedPreviewLog(sandbox / "VCMI_Client_log.txt");
			const std::string installedPreviewOutput((std::istreambuf_iterator<char>(installedPreviewLog)), std::istreambuf_iterator<char>());
			const auto requested = installedPreviewOutput.find("LAN installed-only join requesting fresh lobby preview", finalJoinOffset);
			ASSERT_NE(requested, std::string::npos);
			ASSERT_NE(installedPreviewOutput.find("LAN installed-only join confirmed by fresh lobby preview", requested), std::string::npos)
				<< "Installed-only Join must confirm the live lobby before changing the preset";
			RecordProperty("guiInstalledOnlyFreshPreview", "passed");
			ASSERT_EQ(host.observedGuestNames.size(), installedRegistrationsBefore + 1);
			ASSERT_EQ(host.observedGuestNames.back(), guiGuestName);
			// The replacement client must finish automatic registration through the GUI event loop.
			std::ifstream rejoinedLog(firstLogs / "VCMI_Client_log.txt");
			const std::string rejoinedOutput((std::istreambuf_iterator<char>(rejoinedLog)), std::istreambuf_iterator<char>());
			ASSERT_NE(rejoinedOutput.find("LAN automatic rejoin confirmed on GUI thread"), std::string::npos);
			ASSERT_EQ(hostPayloadBytes(), installedPayloadBefore) << "Installed-only join transferred archive bytes";
			ASSERT_FALSE(fs::exists(firstDataHome / "vcmi" / "lan-mod-archives"));
			ASSERT_EQ(::kill(-guiGroup, 0), 0);
			RecordProperty("guiInstalledOnlyJoinZeroPayload", "passed");
			if(!freshDownloadMatch)
				RecordProperty("guiInstalledOnlyCapacityRaceExplicitJoin", "passed");
			if(!withdrawnInstalledShare.empty())
			{
				ASSERT_TRUE(fs::is_regular_file(withdrawnInstalledShare));
				ASSERT_FALSE(fs::exists(installedLiveShare));
				fs::rename(withdrawnInstalledShare, installedLiveShare);
				RecordProperty("guiInstalledOnlyArchiveWithdrawalZeroPayload", "passed");
			}
			if(freshDownloadMatch)
				RecordProperty("guiFreshInstalledOnlyDirectJoin", "passed");
			else
			{
				if(cancelHostForPreview)
					ASSERT_TRUE(cancelledInstalledProfile) << "The explicit Join must reuse the recovered cancelled guest profile";
				ASSERT_TRUE(recoveredFullRoomProfile) << "The explicit Join must reuse the profile restored after a full-room automatic rejoin rejection";
				RecordProperty("guiFullRoomRecoveredProfileExplicitJoin", "passed");
				ASSERT_TRUE(recoveredRefusedProfile) << "The explicit Join must reuse the profile restored after TCP refusal";
				RecordProperty("guiRefusedProfileExplicitJoin", "passed");
				RecordProperty("guiRejectedOfferThenExplicitJoin", "passed");
			}
		}
		bool guiJoined = false;
		bool secondGuiJoined = false;
		for(int attempt = 0; attempt < 120 && (!guiJoined || !secondGuiJoined); ++attempt)
		{
			network->getContext().restart();
			network->getContext().run_for(std::chrono::milliseconds(250));
			guiJoined = std::find(host.observedGuestNames.begin(), host.observedGuestNames.end(),
				guiGuestName) != host.observedGuestNames.end();
			secondGuiJoined = std::find(host.observedGuestNames.begin(), host.observedGuestNames.end(),
				secondGuiGuestName) != host.observedGuestNames.end();
			int status = 0;
			if(!guiJoined && guiPid > 0 && ::waitpid(guiPid, &status, WNOHANG) == guiPid)
			{
				guiPid = -1;
				break;
			}
			if(!secondGuiJoined && ::kill(-secondGuiGroup, 0) != 0)
				break;
		}
		if(!guiJoined)
		{
			const auto logFile = firstLogs / "VCMI_Client_log.txt";
			std::ifstream log(logFile);
			if(log)
			{
				const std::string contents((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
				ADD_FAILURE() << "Real GUI LAN rejoin failed. Client log tail: "
					<< contents.substr(contents.size() > 2500 ? contents.size() - 2500 : 0);
			}
		}
		EXPECT_TRUE(guiJoined) << "First graphical vcmiclient did not join the live LAN host";
		EXPECT_TRUE(secondGuiJoined) << "Second independent graphical vcmiclient did not join the same host";
		if(!secondGuiJoined)
		{
			const auto logFile = secondLogs / "VCMI_Client_log.txt";
			std::ifstream log(logFile);
			if(log)
			{
				const std::string contents((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
				ADD_FAILURE() << "Second GUI LAN rejoin failed. Client log tail: "
					<< contents.substr(contents.size() > 2500 ? contents.size() - 2500 : 0);
			}
		}
		if(guiJoined && secondGuiJoined)
		{
			// A fresh real server preview proves that both graphical processes are
			// present in the lobby simultaneously, not merely that they connected once.
			PreviewGuest bothGraphicalGuests(true);
			network->getContext().restart();
			network->connectToRemote(bothGraphicalGuests, hostAddress, static_cast<std::uint16_t>(port));
			network->getContext().run_for(std::chrono::seconds(4));
			ASSERT_TRUE(bothGraphicalGuests.error.empty()) << bothGraphicalGuests.error;
			const auto * liveRoom = dynamic_cast<LobbyModSyncPreview *>(bothGraphicalGuests.response.get());
			ASSERT_NE(liveRoom, nullptr);
			for(const auto & name : {guiGuestName, secondGuiGuestName})
				EXPECT_NE(std::find(liveRoom->participantNames.begin(), liveRoom->participantNames.end(), name),
					liveRoom->participantNames.end()) << "GUI guest is no longer in the production lobby: " << name;
			bothGraphicalGuests.connection->close();
		}
		if(guiJoined)
		{
			std::ifstream configFile(modSettings, std::ios::binary);
			const std::string bytes((std::istreambuf_iterator<char>(configFile)), std::istreambuf_iterator<char>());
			JsonNode state(bytes.data(), bytes.size(), "GUI LAN guest mod settings");
			EXPECT_EQ(state["activePreset"].String(), LanModSessionState::temporaryPresetName());
			const auto & tempMods = state["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector();
			EXPECT_NE(std::find(tempMods.begin(), tempMods.end(), JsonNode(requiredMod)), tempMods.end());
			EXPECT_TRUE(state["lanSession"]["relaunchToken"].isNull());
			EXPECT_TRUE(state["presets"][LanModSessionState::temporaryPresetName()]["settings"][cachedRootId][cachedSubmodSetting].Bool());
		}
		if(secondGuiJoined)
		{
			std::ifstream configFile(secondModSettings, std::ios::binary);
			const std::string bytes((std::istreambuf_iterator<char>(configFile)), std::istreambuf_iterator<char>());
			JsonNode state(bytes.data(), bytes.size(), "Second GUI LAN guest mod settings");
			EXPECT_EQ(state["activePreset"].String(), LanModSessionState::temporaryPresetName());
			const auto & tempMods = state["presets"][LanModSessionState::temporaryPresetName()]["mods"].Vector();
			EXPECT_NE(std::find(tempMods.begin(), tempMods.end(), JsonNode(requiredMod)), tempMods.end());
			EXPECT_TRUE(state["presets"][LanModSessionState::temporaryPresetName()]["settings"][cachedRootId][cachedSubmodSetting].Bool());
			EXPECT_TRUE(state["lanSession"]["relaunchToken"].isNull());
		}
		const auto restored = [&](const fs::path & settings, const JsonNode & expected)
		{
			try
			{
				std::ifstream input(settings, std::ios::binary);
				if(!input)
					return false;
				const std::string bytes((std::istreambuf_iterator<char>(input)),
						std::istreambuf_iterator<char>());
				const JsonNode state(bytes.data(), bytes.size(), "Recovered GUI LAN guest settings");
				const auto & name = expected["activePreset"].String();
				return state["lanSession"].isNull()
					&& state["activePreset"].isString() && state["activePreset"].String() == name
					&& state["presets"].toCompactString() == expected["presets"].toCompactString()
					&& state["presets"][LanModSessionState::temporaryPresetName()].isNull();
			}
			catch(const std::exception &)
			{
				return false; // The recovery process may be replacing the settings file.
			}
		};

		// The generated map can finish a deterministic match. An arbitrary
		// owner-supplied map is still useful for testing startup and socket loss.
		bool generatedGuiMatch = false;
		if(guiJoined && secondGuiJoined)
		{
			if(const char * mapResource = std::getenv("VCMI_LAN_TEST_START_MAP"); mapResource && *mapResource)
			{
				auto chosenMap = std::make_shared<CMapInfo>();
				ASSERT_NO_THROW(chosenMap->mapInit(mapResource));
				ASSERT_GE(chosenMap->amountOfHumanControllablePlayers, 3)
					<< "Select an owned map with three human-controllable player slots";

				// The same graphical processes must survive an invalid start and
				// enter the next game without rejoining or downloading any mods.
				const auto payloadBeforeRejectedStart = hostPayloadBytes();
				const auto registrationsBeforeRejectedStart = host.observedGuestNames.size();
				const auto messagesBeforeRejectedStart = host.lobbyMessages;
				const auto readClientLog = [](const fs::path & logDir)
				{
					std::ifstream input(logDir / "VCMI_Client_log.txt");
					return std::string((std::istreambuf_iterator<char>(input)),
						std::istreambuf_iterator<char>());
				};
				LobbySetMap clearMap;
				host.peer->sendPack(clearMap);
				LobbyPrepareStartGame rejectedPrepare;
				host.peer->sendPack(rejectedPrepare);
				LobbyStartGame rejectedStart;
				host.peer->sendPack(rejectedStart);
				const auto rejectedLoading = [&](const fs::path & logDir)
				{
					const auto output = readClientLog(logDir);
					const auto opened = output.find("LAN guest loading screen opened");
					return opened != std::string::npos && output.find(
						"LAN guest loading screen closed by lobby message", opened) != std::string::npos;
				};
				const auto rejectionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
				network->getContext().restart();
				while((host.lobbyMessages == messagesBeforeRejectedStart || !rejectedLoading(firstLogs)
					|| !rejectedLoading(secondLogs)) && std::chrono::steady_clock::now() < rejectionDeadline)
					network->getContext().run_one_for(std::chrono::milliseconds(100));
				ASSERT_GT(host.lobbyMessages, messagesBeforeRejectedStart);
				ASSERT_TRUE(rejectedLoading(firstLogs)) << "First GUI guest remained on the rejected loading screen";
				ASSERT_TRUE(rejectedLoading(secondLogs)) << "Second GUI guest remained on the rejected loading screen";
				ASSERT_FALSE(host.receivedInitializedStart);
				ASSERT_EQ(host.observedGuestNames.size(), registrationsBeforeRejectedStart);
				ASSERT_EQ(hostPayloadBytes(), payloadBeforeRejectedStart);

				std::string mapName = fs::path(mapResource).filename().string();
				std::transform(mapName.begin(), mapName.end(), mapName.begin(),
					[](unsigned char c){ return static_cast<char>(std::tolower(c)); });
				generatedGuiMatch = mapName == "lanthreehumanstartmap.h3m";
				const bool simultaneousGuiMatch = generatedGuiMatch && !freshDownloadMatch
					&& !std::getenv("VCMI_LAN_TEST_SILENT_HOST_PID")
					&& !std::getenv("VCMI_LAN_TEST_DROP_HOST_PID");

				LobbySetMap selectMap;
				selectMap.mapInfo = chosenMap;
				host.peer->sendPack(selectMap);
				if(simultaneousGuiMatch)
				{
					LobbySetSimturns simturns;
					simturns.simturnsInfo.requiredTurns = 3;
					simturns.simturnsInfo.optionalTurns = 3;
					host.peer->sendPack(simturns);
					LobbySetTurnTime timer;
					timer.turnTimerInfo.turnTimer = 300000;
					host.peer->sendPack(timer);
				}
				LobbyPrepareStartGame prepare;
				host.peer->sendPack(prepare);
				LobbyStartGame start;
				host.peer->sendPack(start);
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				network->getContext().restart();
				while(!host.receivedInitializedStart && std::chrono::steady_clock::now() < deadline)
					network->getContext().run_one_for(std::chrono::milliseconds(100));
				ASSERT_TRUE(host.receivedInitializedStart)
					<< "The production server did not initialize and broadcast the game state";
				// Server initialization alone is not enough: both real GUI clients
				// must initialize their own human-controlled gameplay interfaces.
				const auto humanInterfaceColor = [](const fs::path & logDir) -> std::string
				{
					std::ifstream input(logDir / "VCMI_Client_log.txt");
					std::string line;
					while(std::getline(input, line))
					{
						const auto begin = line.find("Player ");
						if(begin == std::string::npos)
							continue;
						const auto end = line.find(" will be lead by human", begin + 7);
						if(end != std::string::npos && end > begin + 7)
							return line.substr(begin + 7, end - begin - 7);
					}
					return {};
				};
				std::string firstHuman;
				std::string secondHuman;
				const auto clientsDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
				while(std::chrono::steady_clock::now() < clientsDeadline)
				{
					firstHuman = humanInterfaceColor(firstLogs);
					secondHuman = humanInterfaceColor(secondLogs);
					if(!firstHuman.empty() && !secondHuman.empty())
						break;
					network->getContext().restart();
					network->getContext().run_for(std::chrono::milliseconds(150));
				}
				EXPECT_FALSE(firstHuman.empty())
					<< "First GUI did not initialize a human gameplay interface after LobbyStartGame";
				EXPECT_FALSE(secondHuman.empty())
					<< "Second GUI did not initialize a human gameplay interface after LobbyStartGame";
				if(!firstHuman.empty() && !secondHuman.empty())
					EXPECT_NE(firstHuman, secondHuman)
						<< "Both LAN guests were assigned the same playable color";
				for(const auto & logDir : {firstLogs, secondLogs})
				{
					std::ifstream input(logDir / "VCMI_Client_log.txt");
					const std::string output((std::istreambuf_iterator<char>(input)),
						std::istreambuf_iterator<char>());
					const auto rejected = output.find("LAN guest loading screen closed by lobby message");
					ASSERT_NE(rejected, std::string::npos) << logDir;
					const auto opened = output.find("LAN guest loading screen opened", rejected);
					ASSERT_NE(opened, std::string::npos) << "GUI guest must open a new loading screen on retry: " << logDir;
					const auto completed = output.find("Lobby loading screen received final progress", opened);
					ASSERT_NE(completed, std::string::npos) << logDir;
					const auto finished = output.find("LAN guest loading screen finished before gameplay initialization", completed);
					ASSERT_NE(finished, std::string::npos) << "GUI guest did not finish its loading UI on LobbyStartGame: " << logDir;
					const auto gameplay = output.find(" will be lead by human");
					ASSERT_NE(gameplay, std::string::npos) << logDir;
					ASSERT_LT(finished, gameplay) << "GUI guest must finish the loading screen before entering gameplay: " << logDir;
				}
				ASSERT_EQ(host.observedGuestNames.size(), registrationsBeforeRejectedStart);
				ASSERT_EQ(hostPayloadBytes(), payloadBeforeRejectedStart);
				RecordProperty("guiBothGuestsRecoveredRejectedStart", "passed");
				RecordProperty("guiBothGuestsFinishedLoadingBeforeGameplay", "passed");
				if(!secondHuman.empty())
				{
					std::ifstream clientLog(secondLogs / "VCMI_Client_log.txt");
					const std::string output((std::istreambuf_iterator<char>(clientLog)),
						std::istreambuf_iterator<char>());
					EXPECT_NE(output.find("Mounted verified LAN host mod: " + cachedRootId),
						std::string::npos) << "Second GUI did not mount its previously cached host root";
					EXPECT_NE(output.find("Loading mod: OK (" + cachedRootId + ")"),
						std::string::npos) << "Second GUI did not load the cached mod into gameplay";
					EXPECT_NE(output.find("Loading mod: OK (" + cachedSubmodId + ")"),
						std::string::npos) << "Second GUI did not load the host-required cached submod";
					EXPECT_FALSE(fs::exists(secondUserData / "Mods" / cachedRootId))
						<< "Cached host mod must not be installed over a private version";
					EXPECT_NE(output.find("Loading mod: OK (" + std::string(requiredMod) + ")"), std::string::npos);
					EXPECT_EQ(output.find("Loading mod: OK (" + guiPrivateRoot + ")"), std::string::npos);
					EXPECT_EQ(output.find("Loading mod: OK (" + guiPrivateSubmod + ")"), std::string::npos);
				}
				// Both GUI guests must remain connected while the production server
				// processes gameplay packets from its registered human host.
				if(generatedGuiMatch)
				{
					ASSERT_TRUE(host.ownedGameplayColor.has_value());
					ASSERT_NE(host.activeGameState, nullptr);
					network->getContext().restart();
					const auto turnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					while(!host.notifiedGameplayTurns.contains(*host.ownedGameplayColor)
						&& std::chrono::steady_clock::now() < turnDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(host.notifiedGameplayTurns.contains(*host.ownedGameplayColor))
						<< "Production server did not start the host turn with two GUI guests present";
					const CGHeroInstance * hostHero = nullptr;
					for(int heroIndex = 0; heroIndex < 3; ++heroIndex)
					{
						const auto * hero = host.activeGameState->getMap().getHero(HeroTypeID(heroIndex));
						if(hero && hero->getOwner() == *host.ownedGameplayColor)
							hostHero = hero;
					}
					ASSERT_NE(hostHero, nullptr);
					const auto origin = hostHero->anchorPos();
					const int3 destination(origin.x + 1, origin.y, origin.z);
					MoveHero move({destination}, EPathfindingLayer::LAND, hostHero->id, false);
					move.player = *host.ownedGameplayColor;
					move.requestID = 2;
					host.heroMoveResults.erase(move.requestID);
					host.lastSuccessfulHeroDestination.reset();
					host.peer->sendPack(move);
					network->getContext().restart();
					const auto moveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					while((!host.heroMoveResults.contains(move.requestID) || !host.lastSuccessfulHeroDestination.has_value())
						&& std::chrono::steady_clock::now() < moveDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(host.heroMoveResults.contains(move.requestID));
					ASSERT_TRUE(host.heroMoveResults.at(move.requestID))
						<< "Production server rejected host movement while both GUI guests were present";
					ASSERT_TRUE(host.lastSuccessfulHeroDestination.has_value());
					EXPECT_EQ(*host.lastSuccessfulHeroDestination, destination);

					// The server result alone cannot establish that either SDL client processed the move.
					const auto movementMarker = "Hero movement applied for player " + host.ownedGameplayColor->toString();
					const auto bothGuestsAppliedMove = [&]()
					{
						return readClientLog(firstLogs).find(movementMarker) != std::string::npos
							&& readClientLog(secondLogs).find(movementMarker) != std::string::npos;
					};
					const auto guestMoveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					network->getContext().restart();
					while(!bothGuestsAppliedMove() && std::chrono::steady_clock::now() < guestMoveDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(bothGuestsAppliedMove())
						<< "Both real graphical clients must apply the host's movement before the host ends its turn";
					RecordProperty("guiBothGuestsAppliedHostMovement", "passed");

					if(simultaneousGuiMatch)
					{
						// The host remains in its first turn while both SDL clients submit EndTurn.
						const auto guestsDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
						network->getContext().restart();
						while(host.completedGameplayTurns.size() < 2
							&& std::chrono::steady_clock::now() < guestsDeadline)
							network->getContext().run_one_for(std::chrono::milliseconds(50));
						ASSERT_EQ(host.notifiedGameplayTurns.size(), 3U);
						ASSERT_EQ(host.completedGameplayTurns.size(), 2U)
							<< "Both GUI guests must complete their simultaneous turn before the host";
						ASSERT_FALSE(host.completedGameplayTurns.contains(*host.ownedGameplayColor));
						ASSERT_FALSE(host.observedGameplayDays.contains(2U));
						// These guests own one local human each, despite three humans in the match.
						for(const auto & [logDir, color] : {std::make_pair(firstLogs, firstHuman),
							std::make_pair(secondLogs, secondHuman)})
						{
							const auto output = readClientLog(logDir);
							const auto mode = output.find("Human turn confirmation mode for player " + color + ": direct");
							ASSERT_NE(mode, std::string::npos) << "Network guest incorrectly required local hotseat handover";
							ASSERT_NE(output.find("Human turn accepted for player " + color, mode), std::string::npos);
						}
						// Observe the server's timer state and the actual SDL clients' fresh
						// timer packets while both guests wait for the still-active host.
						const auto hostColor = *host.ownedGameplayColor;
						const auto endedTimersReady = [&]()
						{
							const auto & timers = host.observedTurnTimers;
							if(!timers.contains(hostColor))
								return false;
							const auto & active = timers.at(hostColor);
							if(!active.isActive || active.isTurnEnded || active.turnTimer <= 0)
								return false;
							for(const auto color : host.completedGameplayTurns)
								if(!timers.contains(color) || !timers.at(color).isTurnEnded)
									return false;
							return true;
						};
						const auto endedTimersDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
						network->getContext().restart();
						while(!endedTimersReady() && std::chrono::steady_clock::now() < endedTimersDeadline)
							network->getContext().run_one_for(std::chrono::milliseconds(50));
						ASSERT_TRUE(endedTimersReady()) << "Both GUI guests must have ended clocks while the host clock remains active";
						std::map<PlayerColor, int> endedTimes;
						for(const auto color : host.completedGameplayTurns)
							endedTimes.emplace(color, host.observedTurnTimers.at(color).turnTimer);
						const int hostTimeBefore = host.observedTurnTimers.at(hostColor).turnTimer;
						const auto firstTimerOffset = readClientLog(firstLogs).size();
						const auto secondTimerOffset = readClientLog(secondLogs).size();
						const auto receivedHostCountdown = [&](const fs::path & logDir, std::size_t offset)
						{
							const auto output = readClientLog(logDir);
							if(output.size() < offset)
								return false;
							const std::string marker = "Server sets turn timer {turn: ";
							const std::string suffix = "} for " + hostColor.toString();
							std::istringstream lines(output.substr(offset));
							std::string line;
							long previous = 0;
							while(std::getline(lines, line))
							{
								const auto position = line.find(marker);
								if(position == std::string::npos || !line.ends_with(suffix))
									continue;
								const char * begin = line.c_str() + position + marker.size();
								char * end = nullptr;
								const long value = std::strtol(begin, &end, 10);
								if(end == begin || *end != ',' || value <= 0 || value > 300000)
									continue;
								if(previous > value)
									return true;
								previous = value;
							}
							return false;
						};
						const auto bothReceiveCountdown = [&]()
						{
							return endedTimersReady()
								&& host.observedTurnTimers.at(hostColor).turnTimer < hostTimeBefore
								&& receivedHostCountdown(firstLogs, firstTimerOffset)
								&& receivedHostCountdown(secondLogs, secondTimerOffset);
						};
						const auto guiTimerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
						network->getContext().restart();
						while(!bothReceiveCountdown() && std::chrono::steady_clock::now() < guiTimerDeadline)
							network->getContext().run_one_for(std::chrono::milliseconds(50));
						ASSERT_TRUE(bothReceiveCountdown())
							<< "Both waiting SDL guests must process fresh running host timer updates";
						for(const auto & [color, value] : endedTimes)
							ASSERT_EQ(host.observedTurnTimers.at(color).turnTimer, value)
								<< "A completed GUI guest turn must not consume time";
						ASSERT_FALSE(host.observedGameplayDays.contains(2U));
						RecordProperty("guiRepeatTimedWaitingGuests", "passed");

						// Both guests are now waiting for the host, not making their own turns.
						// Exercise fresh remote movement in this state as well as during active turns.
						const auto moveWhileGuestsWait = [&](const int3 & target, int requestID)
						{
							host.heroMoveResults.erase(requestID);
							host.lastSuccessfulHeroDestination.reset();
							const auto firstOffset = readClientLog(firstLogs).size();
							const auto secondOffset = readClientLog(secondLogs).size();
							MoveHero remoteMove({target}, EPathfindingLayer::LAND, hostHero->id, false);
							remoteMove.player = *host.ownedGameplayColor;
							remoteMove.requestID = requestID;
							host.peer->sendPack(remoteMove);
							const auto bothApplied = [&]()
							{
								return readClientLog(firstLogs).find(movementMarker, firstOffset) != std::string::npos
									&& readClientLog(secondLogs).find(movementMarker, secondOffset) != std::string::npos;
							};
							const auto moveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
							network->getContext().restart();
							while((!host.heroMoveResults.contains(requestID) || !host.lastSuccessfulHeroDestination.has_value()
								|| !bothApplied()) && std::chrono::steady_clock::now() < moveDeadline)
								network->getContext().run_one_for(std::chrono::milliseconds(50));
							ASSERT_TRUE(host.heroMoveResults.contains(requestID));
							ASSERT_TRUE(host.heroMoveResults.at(requestID));
							ASSERT_TRUE(host.lastSuccessfulHeroDestination.has_value());
							ASSERT_EQ(*host.lastSuccessfulHeroDestination, target);
							ASSERT_TRUE(bothApplied()) << "Both waiting GUI guests must still process host movement";
							ASSERT_FALSE(host.observedGameplayDays.contains(2U));
						};
						ASSERT_NO_FATAL_FAILURE(moveWhileGuestsWait(origin, 5));
						ASSERT_NO_FATAL_FAILURE(moveWhileGuestsWait(destination, 6));
						ASSERT_TRUE(guiArchivePayloadAfterJoin.has_value());
						ASSERT_EQ(hostPayloadBytes(), *guiArchivePayloadAfterJoin);
						RecordProperty("guiRepeatSimultaneousTurns", "passed");
					}

					EndTurn finishTurn;
					finishTurn.player = *host.ownedGameplayColor;
					finishTurn.requestID = 1;
					host.peer->sendPack(finishTurn);
					network->getContext().restart();
					const auto endDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					while(!host.endTurnAccepted.has_value() && std::chrono::steady_clock::now() < endDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(host.endTurnAccepted.has_value());
					ASSERT_TRUE(host.endTurnAccepted.value())
						<< "Production server rejected host end-turn while both GUI guests were present";

					// Both desktop guests use the existing GUI --autoSkip mode, which
					// submits EndTurn through the actual adventure-map interface.
					// The production server must broadcast all three completed turns
					// and advance the calendar before the host disconnects.
					const std::set<std::string> expectedHumans = {
						"LAN integration host", guiGuestName, secondGuiGuestName};
					ASSERT_EQ(host.initializedHumanPlayers, expectedHumans);
					network->getContext().restart();
					const auto nextDayDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
					while((host.completedGameplayTurns.size() < expectedHumans.size()
						|| !host.observedGameplayDays.contains(2U))
						&& std::chrono::steady_clock::now() < nextDayDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_EQ(host.completedGameplayTurns.size(), expectedHumans.size())
						<< "Both real GUI guests must finish their first turn through the client interface";
					ASSERT_TRUE(host.completedGameplayTurns.contains(*host.ownedGameplayColor));
					ASSERT_TRUE(host.observedGameplayDays.contains(2U))
						<< "Production server never advanced to day two with both GUI guests";
					ASSERT_TRUE(host.gameplayOutcomes.empty());

					// The host moved east on day one. Return to the original tile
					// before victory or the active-game host interruption.
					const auto winner = *host.ownedGameplayColor;
					const auto secondHostTurn = [&]()
					{
						const auto found = host.gameplayTurnStarts.find(winner);
						return found != host.gameplayTurnStarts.end() && found->second >= 2;
					};
					network->getContext().restart();
					const auto secondTurnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					while(!secondHostTurn() && std::chrono::steady_clock::now() < secondTurnDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(secondHostTurn());
					host.heroMoveResults.erase(3);
					host.lastSuccessfulHeroDestination.reset();
					MoveHero returnToOrigin({origin}, EPathfindingLayer::LAND, hostHero->id, false);
					returnToOrigin.player = winner;
					returnToOrigin.requestID = 3;
					const auto firstLogOffset = readClientLog(firstLogs).size();
					const auto secondLogOffset = readClientLog(secondLogs).size();
					host.peer->sendPack(returnToOrigin);
					network->getContext().restart();
					const auto returnDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					while((!host.heroMoveResults.contains(returnToOrigin.requestID) || !host.lastSuccessfulHeroDestination.has_value())
						&& std::chrono::steady_clock::now() < returnDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(host.heroMoveResults.contains(returnToOrigin.requestID));
					ASSERT_TRUE(host.heroMoveResults.at(returnToOrigin.requestID));
					ASSERT_TRUE(host.lastSuccessfulHeroDestination.has_value());
					ASSERT_EQ(*host.lastSuccessfulHeroDestination, origin);

					const auto bothGuestsAppliedSecondDayMove = [&]()
					{
						return readClientLog(firstLogs).find(movementMarker, firstLogOffset) != std::string::npos
							&& readClientLog(secondLogs).find(movementMarker, secondLogOffset) != std::string::npos;
					};
					const auto secondDayMoveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					network->getContext().restart();
					while(!bothGuestsAppliedSecondDayMove() && std::chrono::steady_clock::now() < secondDayMoveDeadline)
						network->getContext().run_one_for(std::chrono::milliseconds(50));
					ASSERT_TRUE(bothGuestsAppliedSecondDayMove())
						<< "Both real graphical clients must still apply host movement after the calendar advances";
					ASSERT_TRUE(guiArchivePayloadAfterJoin.has_value());
					ASSERT_EQ(hostPayloadBytes(), *guiArchivePayloadAfterJoin);
					RecordProperty("guiBothGuestsAppliedSecondDayMovement", "passed");

					const char * silentHost = std::getenv("VCMI_LAN_TEST_SILENT_HOST_PID");
					const char * droppedHost = std::getenv("VCMI_LAN_TEST_DROP_HOST_PID");
					if(silentHost || droppedHost)
					{
						ASSERT_FALSE(silentHost && droppedHost);
						// Both modes run against the disposable server created by the acceptance runner.
						const auto hostPid = static_cast<pid_t>(std::stol(silentHost ? silentHost : droppedHost));
						ASSERT_GT(hostPid, 1);
						const auto * fixturePid = std::getenv("VCMI_LAN_TEST_GUI_HOST_PID");
						ASSERT_NE(fixturePid, nullptr);
						ASSERT_EQ(hostPid, static_cast<pid_t>(std::stol(fixturePid)));
						// A replacement client truncates the default log. Preserve the active
						// process's log before injecting the transport failure, just as on match completion.
						const auto firstLive = firstLogs / "LAN_interrupted_match_log.txt";
						const auto secondLive = secondLogs / "LAN_interrupted_match_log.txt";
						const auto firstPersonal = firstLogs / "VCMI_Client_log.txt";
						const auto secondPersonal = secondLogs / "VCMI_Client_log.txt";
						ASSERT_FALSE(fs::exists(firstLive));
						ASSERT_FALSE(fs::exists(secondLive));
						ASSERT_NO_THROW(fs::rename(firstPersonal, firstLive));
						ASSERT_NO_THROW(fs::rename(secondPersonal, secondLive));
						const auto beforeLossPayload = hostPayloadBytes();
						ASSERT_TRUE(guiArchivePayloadAfterJoin.has_value());
						ASSERT_EQ(beforeLossPayload, *guiArchivePayloadAfterJoin);
						ASSERT_EQ(::kill(hostPid, silentHost ? SIGSTOP : SIGKILL), 0);
						const auto resumeHost = vstd::makeScopeGuard([&](){ if(silentHost) ::kill(hostPid, SIGCONT); });
						const auto readLog = [](const fs::path & path)
						{
							std::ifstream input(path);
							return std::string((std::istreambuf_iterator<char>(input)),
								std::istreambuf_iterator<char>());
						};
						const auto recovered = [&](const fs::path & oldLog, const fs::path & newLog,
							const fs::path & settings, const JsonNode & expected)
						{
							const auto oldOutput = readLog(oldLog);
							const auto newOutput = readLog(newLog);
							return oldOutput.find("Lost connection to server! Connection has been closed") != std::string::npos
								&& (!silentHost || oldOutput.find("TCP receive inactivity timeout; closing connection") != std::string::npos)
								&& oldOutput.find("Scenario result screen opened:") == std::string::npos
								&& oldOutput.find("Restarted client with personal mods, process ID:") != std::string::npos
								&& oldOutput.find("LAN gameplay disconnected; restored personal mod preset")
									< oldOutput.find("Restarted client with personal mods, process ID:")
								&& newOutput.find("Initialization of VCMI (together):") != std::string::npos
								&& newOutput.find("Loading mod: OK (" + std::string(requiredMod) + ")") == std::string::npos
								&& newOutput.find("Loading mod: OK (" + cachedRootId + ")") == std::string::npos
								&& newOutput.find("Loading mod: OK (" + cachedSubmodId + ")") == std::string::npos
								&& newOutput.find("Rejoining selected LAN host after mod preset relaunch") == std::string::npos
								&& restored(settings, expected);
						};
						const auto recoveryDeadline = std::chrono::steady_clock::now()
							+ std::chrono::seconds(silentHost ? 250 : 120);
						bool firstRecovered = false;
						bool secondRecovered = false;
						while(std::chrono::steady_clock::now() < recoveryDeadline)
						{
							firstRecovered = recovered(firstLive, firstPersonal, modSettings, original);
							secondRecovered = recovered(secondLive, secondPersonal, secondModSettings, secondOriginal);
							if(firstRecovered && secondRecovered)
								break;
							std::this_thread::sleep_for(std::chrono::milliseconds(250));
						}
						ASSERT_TRUE(firstRecovered) << "Installed-only GUI guest did not restore and reload after active host loss";
						ASSERT_TRUE(secondRecovered) << "Archive GUI guest did not restore and reload after active host loss";
						const auto personalOutput = readLog(secondPersonal);
						ASSERT_NE(personalOutput.find("Loading mod: OK (" + guiPrivateRoot + ")"), std::string::npos);
						ASSERT_NE(personalOutput.find("Loading mod: OK (" + guiPrivateSubmod + ")"), std::string::npos);
						ASSERT_EQ(ModArchiveDigest::sha256File(privateDefinition), privateDefinitionHash);
						ASSERT_EQ(ModArchiveDigest::sha256File(privateSubmodDefinition), privateSubmodHash);
						if(silentHost)
							ASSERT_EQ(::kill(hostPid, 0), 0) << "Silent host must still exist when guests recover";
						ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(
							secondUserData, cachedRootId, cachedOffer->second.sha256));
						ASSERT_FALSE(fs::exists(secondUserData / "Mods" / cachedRootId));
						ASSERT_EQ(hostPayloadBytes(), beforeLossPayload);
						RecordProperty(silentHost ? "guiSilentHostLossPersonalReload"
							: "guiAbruptHostLossPersonalReload", "passed");
						if(droppedHost)
						{
							ASSERT_TRUE(host.gameplayOutcomes.empty());
							if(freshDownloadMatch)
								RecordProperty("guiFreshDownloadHostLossPersonalReload", "passed");
							// Restart a real server with the same published archives, but separate
							// telemetry, and rejoin from the recovered guest's existing profile.
							const char * replacementData = std::getenv("VCMI_LAN_TEST_GUI_REPLACEMENT_HOST_DATA");
							const char * replacementConfig = std::getenv("VCMI_LAN_TEST_GUI_REPLACEMENT_HOST_CONFIG");
							ASSERT_NE(replacementData, nullptr);
							ASSERT_NE(replacementConfig, nullptr);
							ASSERT_EQ(hostAddress, "127.0.0.1");
							ASSERT_TRUE(guiArchiveWriteTimeAfterJoin.has_value());
							const auto retained = LanModArchiveCache::findVerifiedArchive(
								secondUserData, cachedRootId, cachedOffer->second.sha256);
							ASSERT_TRUE(retained);
							ASSERT_EQ(fs::last_write_time(*retained), *guiArchiveWriteTimeAfterJoin);
							ASSERT_GT(secondGuiGroup, 1);
							ASSERT_EQ(::kill(-secondGuiGroup, SIGKILL), 0);
							secondGuiGroup = -1;
							fs::rename(secondPersonal, secondLogs / "LAN_first_loss_restored_log.txt");

							HostClient replacementHost;
							PreviewGuest replacementPreview(true);
							auto replacementNetwork = INetworkHandler::createHandler();
							using Tcp = boost::asio::ip::tcp;
							Tcp::acceptor portReservation(replacementNetwork->getContext());
							portReservation.open(Tcp::v4());
							portReservation.bind(Tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
							const auto replacementPort = portReservation.local_endpoint().port();
							const auto replacementPortText = std::to_string(replacementPort);
							portReservation.close();
							const auto replacementExecutable = fs::current_path() / "vcmiserver";
							const auto replacementCache = sandbox / "replacement-host-cache";
							ASSERT_TRUE(fs::is_regular_file(replacementExecutable));
							ASSERT_TRUE(fs::create_directories(replacementCache));
							const pid_t replacementPid = ::fork();
							if(replacementPid == 0)
							{
								::setenv("XDG_DATA_HOME", replacementData, 1);
								::setenv("XDG_CONFIG_HOME", replacementConfig, 1);
								::setenv("XDG_CACHE_HOME", replacementCache.c_str(), 1);
								::execl(replacementExecutable.c_str(), replacementExecutable.c_str(),
									"--port", replacementPortText.c_str(), static_cast<char *>(nullptr));
								::_exit(127);
							}
							ASSERT_GT(replacementPid, 0);
							const auto stopReplacement = vstd::makeScopeGuard([&]()
							{
								::kill(replacementPid, SIGKILL);
								int status = 0;
								while(::waitpid(replacementPid, &status, 0) == -1 && errno == EINTR) {}
							});
							std::this_thread::sleep_for(std::chrono::seconds(10));
							replacementNetwork->connectToRemote(replacementHost, hostAddress, replacementPort);
							replacementNetwork->getContext().run_for(std::chrono::seconds(5));
							ASSERT_TRUE(replacementHost.joined) << replacementHost.error;

							const auto replacementLog = replacementCache / "vcmi" / "VCMI_Server_log.txt";
							const auto waitReplacement = [&](const auto & condition, int seconds)
							{
								const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
								while(std::chrono::steady_clock::now() < deadline)
								{
									if(condition())
										return true;
									replacementNetwork->getContext().restart();
									replacementNetwork->getContext().run_for(std::chrono::milliseconds(100));
								}
								return condition();
							};
							ASSERT_EQ(::kill(-guiGroup, SIGKILL), 0);
							fs::rename(firstPersonal, firstLogs / "LAN_first_loss_restored_log.txt");
							pid_t installedRetryGroup = -1;
							const auto stopInstalledRetry = vstd::makeScopeGuard([&]()
							{
								if(installedRetryGroup > 0)
									::kill(-installedRetryGroup, SIGKILL);
							});
							const auto rejoinRecovered = [&](const fs::path & config, const fs::path & data,
								const fs::path & cache, const fs::path & settings, const JsonNode & expected,
								const fs::path & retryLogs, const std::string & readyMarker,
								const std::string & confirmationMarker, const std::string & guestName, pid_t & group)
							{
								ASSERT_TRUE(fs::create_directories(retryLogs));
								pid_t retryPid = ::fork();
								if(retryPid == 0)
								{
									if(::setpgid(0, 0) != 0)
										::_exit(126);
									::setenv("XDG_CONFIG_HOME", config.c_str(), 1);
									::setenv("XDG_DATA_HOME", data.c_str(), 1);
									::setenv("XDG_CACHE_HOME", cache.c_str(), 1);
									::setenv("SDL_AUDIODRIVER", "dummy", 1);
									::execl(executable.c_str(), executable.c_str(), "--nointro", "--autoSkip",
										"--logLocation", retryLogs.c_str(), "--lan-preview-host", hostAddress.c_str(),
										"--lan-preview-port", replacementPortText.c_str(), static_cast<char *>(nullptr));
									::_exit(127);
								}
								ASSERT_GT(retryPid, 0);
								group = retryPid;
								const auto reapRetry = vstd::makeScopeGuard([&]()
								{
									if(retryPid > 0)
									{
										::kill(retryPid, SIGKILL);
										int status = 0;
										while(::waitpid(retryPid, &status, 0) == -1 && errno == EINTR) {}
									}
								});
								const auto retryLog = retryLogs / "VCMI_Client_log.txt";
								ASSERT_TRUE(waitReplacement([&]()
								{
									return readLog(retryLog).find(readyMarker) != std::string::npos;
								}, 40));
								ASSERT_TRUE(restored(settings, expected));
								const auto previousJoins = replacementHost.observedGuestNames.size();
								const auto retryPidText = std::to_string(retryPid);
								const pid_t inputPid = ::fork();
								if(inputPid == 0)
								{
									::execlp("xdotool", "xdotool", "search", "--all", "--onlyvisible",
										"--pid", retryPidText.c_str(), "--limit", "1", "windowfocus", "%1",
										"key", "--window", "0", "--clearmodifiers", "Return", static_cast<char *>(nullptr));
									::_exit(127);
								}
								ASSERT_GT(inputPid, 0);
								int inputStatus = 0;
								pid_t waited;
								do { waited = ::waitpid(inputPid, &inputStatus, 0); } while(waited == -1 && errno == EINTR);
								ASSERT_EQ(waited, inputPid);
								ASSERT_TRUE(WIFEXITED(inputStatus) && WEXITSTATUS(inputStatus) == 0);
								ASSERT_TRUE(waitReplacement([&]()
								{
									if(retryPid > 0)
									{
										int status = 0;
										if(::waitpid(retryPid, &status, WNOHANG) == retryPid)
										{
											retryPid = -1;
											EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
										}
									}
									return retryPid == -1 && replacementHost.observedGuestNames.size() > previousJoins;
								}, 120));
								ASSERT_EQ(replacementHost.observedGuestNames.size(), previousJoins + 1);
								ASSERT_EQ(replacementHost.observedGuestNames.back(), guestName);
								const auto retryOutput = readLog(retryLog);
								ASSERT_NE(retryOutput.find(confirmationMarker), std::string::npos);
								ASSERT_EQ(retryOutput.find("LAN archive trust dialog opened"), std::string::npos);
							};
							ASSERT_NO_FATAL_FAILURE(rejoinRecovered(configRoot, firstDataHome, firstCacheHome,
								modSettings, original, sandbox / "post-loss-installed-preview",
								"LAN mod preview ready with installed mods only",
								"LAN installed-only join confirmed by fresh lobby preview", guiGuestName, installedRetryGroup));
							ASSERT_NO_FATAL_FAILURE(rejoinRecovered(secondConfigRoot, secondDataHome, secondCacheHome,
								secondModSettings, secondOriginal, sandbox / "post-loss-cached-preview",
								"LAN mod preview ready with approved cached archives",
								"LAN prepared archives confirmed by fresh lobby preview", secondGuiGuestName, secondGuiGroup));
							ASSERT_TRUE(waitReplacement([&]()
							{
								const auto output = readLog(secondPersonal);
								return output.find("Mounted verified LAN host mod: " + cachedRootId) != std::string::npos
									&& output.find("Loading mod: OK (" + cachedSubmodId + ")") != std::string::npos;
							}, 40));
							replacementNetwork->getContext().restart();
							replacementNetwork->connectToRemote(replacementPreview, hostAddress, replacementPort);
							replacementNetwork->getContext().run_for(std::chrono::seconds(4));
							const auto * replacementRoom = dynamic_cast<LobbyModSyncPreview *>(replacementPreview.response.get());
							ASSERT_NE(replacementRoom, nullptr);
							ASSERT_EQ(replacementRoom->participantNames.size(), 3U);
							ASSERT_EQ(std::count(replacementRoom->participantNames.begin(), replacementRoom->participantNames.end(), guiGuestName), 1);
							ASSERT_EQ(std::count(replacementRoom->participantNames.begin(), replacementRoom->participantNames.end(),
								secondGuiGuestName), 1);
							ASSERT_EQ(ModVerificationInfo::fingerprintLanHostOffer(replacementRoom->mods, replacementRoom->archives),
								ModVerificationInfo::fingerprintLanHostOffer(syncedMods->mods, syncedMods->archives));
							replacementPreview.connection->close();
							const auto repeatArchive = LanModArchiveCache::findVerifiedArchive(
								secondUserData, cachedRootId, cachedOffer->second.sha256);
							ASSERT_EQ(repeatArchive, retained);
							ASSERT_EQ(fs::last_write_time(*repeatArchive), *guiArchiveWriteTimeAfterJoin);
							ASSERT_FALSE(fs::exists(secondUserData / "Mods" / cachedRootId));
							ASSERT_FALSE(restored(modSettings, original));
							ASSERT_FALSE(restored(secondModSettings, secondOriginal));
							const auto replacementOutput = readLog(replacementLog);
							ASSERT_NE(replacementOutput.find("LAN archive offer: root=" + cachedRootId
								+ " sha256=" + cachedOffer->second.sha256), std::string::npos);
							ASSERT_EQ(replacementOutput.find("LAN archive payload:"), std::string::npos);
							LobbySetMap retryMap;
							retryMap.mapInfo = chosenMap;
							replacementHost.peer->sendPack(retryMap);
							LobbyPrepareStartGame retryPrepare;
							replacementHost.peer->sendPack(retryPrepare);
							LobbyStartGame retryStart;
							replacementHost.peer->sendPack(retryStart);
							ASSERT_TRUE(waitReplacement([&](){ return replacementHost.receivedInitializedStart; }, 60));
							ASSERT_EQ(replacementHost.initializedHumanPlayers, expectedHumans);
							ASSERT_TRUE(replacementHost.ownedGameplayColor.has_value());
							ASSERT_NE(replacementHost.activeGameState, nullptr);
							const auto retryWinner = *replacementHost.ownedGameplayColor;
							ASSERT_TRUE(waitReplacement([&]()
							{
								return !humanInterfaceColor(firstLogs).empty() && !humanInterfaceColor(secondLogs).empty()
									&& replacementHost.notifiedGameplayTurns.contains(retryWinner);
							}, 40));
							ASSERT_NE(humanInterfaceColor(firstLogs), humanInterfaceColor(secondLogs));
							const CGHeroInstance * retryHero = nullptr;
							for(int heroIndex = 0; heroIndex < 3; ++heroIndex)
							{
								const auto * hero = replacementHost.activeGameState->getMap().getHero(HeroTypeID(heroIndex));
								if(hero && hero->getOwner() == retryWinner)
									retryHero = hero;
							}
							ASSERT_NE(retryHero, nullptr);
							const auto retryOrigin = retryHero->anchorPos();
							const int3 retryDestination(retryOrigin.x + 1, retryOrigin.y, retryOrigin.z);
							const auto retryMovementMarker = "Hero movement applied for player " + retryWinner.toString();
							const auto retryMove = [&](const int3 & target, int requestID)
							{
								const auto firstOffset = readLog(firstPersonal).size();
								const auto secondOffset = readLog(secondPersonal).size();
								replacementHost.lastSuccessfulHeroDestination.reset();
								MoveHero move({target}, EPathfindingLayer::LAND, retryHero->id, false);
								move.player = retryWinner;
								move.requestID = requestID;
								replacementHost.peer->sendPack(move);
								ASSERT_TRUE(waitReplacement([&]()
								{
									return replacementHost.heroMoveResults.contains(requestID)
										&& replacementHost.lastSuccessfulHeroDestination.has_value()
										&& readLog(firstPersonal).find(retryMovementMarker, firstOffset) != std::string::npos
										&& readLog(secondPersonal).find(retryMovementMarker, secondOffset) != std::string::npos;
								}, 20));
								ASSERT_TRUE(replacementHost.heroMoveResults.at(requestID));
								ASSERT_EQ(*replacementHost.lastSuccessfulHeroDestination, target);
							};
							ASSERT_NO_FATAL_FAILURE(retryMove(retryDestination, 2));
							EndTurn retryEnd;
							retryEnd.player = retryWinner;
							retryEnd.requestID = 1;
							replacementHost.peer->sendPack(retryEnd);
							ASSERT_TRUE(waitReplacement([&]()
							{
								const auto starts = replacementHost.gameplayTurnStarts.find(retryWinner);
								return replacementHost.endTurnAccepted.has_value()
									&& replacementHost.completedGameplayTurns.size() == expectedHumans.size()
									&& replacementHost.observedGameplayDays.contains(2U)
									&& starts != replacementHost.gameplayTurnStarts.end() && starts->second >= 2;
							}, 60));
							ASSERT_TRUE(*replacementHost.endTurnAccepted);
							ASSERT_TRUE(replacementHost.gameplayOutcomes.empty());
							ASSERT_NO_FATAL_FAILURE(retryMove(retryOrigin, 3));
							std::optional<int3> retryObjective;
							for(const auto & object : replacementHost.activeGameState->getMap().getObjects())
							{
								if(!object || object->ID != Obj::RESOURCE)
									continue;
								const auto target = retryHero->convertFromVisitablePos(object->visitablePos());
								if(target.z == retryOrigin.z && std::abs(target.x - retryOrigin.x) <= 1
									&& std::abs(target.y - retryOrigin.y) <= 1 && target != retryOrigin)
								{
									ASSERT_FALSE(retryObjective.has_value());
									retryObjective = target;
								}
							}
							ASSERT_TRUE(retryObjective.has_value());
							std::map<PlayerColor, bool> retryOutcomes;
							for(const auto color : replacementHost.completedGameplayTurns)
								retryOutcomes.emplace(color, color == retryWinner);
							const auto firstRetryMatch = firstLogs / "LAN_post_loss_match_log.txt";
							const auto secondRetryMatch = secondLogs / "LAN_post_loss_match_log.txt";
							fs::rename(firstPersonal, firstRetryMatch);
							fs::rename(secondPersonal, secondRetryMatch);
							MoveHero retryCollect({*retryObjective}, EPathfindingLayer::LAND, retryHero->id, false);
							retryCollect.player = retryWinner;
							retryCollect.requestID = 4;
							replacementHost.peer->sendPack(retryCollect);
							const auto retryFinished = [&](const fs::path & matchLog, const fs::path & personalLog)
							{
								const auto match = readLog(matchLog);
								const auto personal = readLog(personalLog);
								return match.find("Scenario result screen opened: defeat") != std::string::npos
									&& match.find("Restarted client with personal mods, process ID:") != std::string::npos
									&& personal.find("Initialization of VCMI (together):") != std::string::npos
									&& personal.find("Loading mod: OK (" + cachedRootId + ")") == std::string::npos
									&& personal.find("Loading mod: OK (" + cachedSubmodId + ")") == std::string::npos
									&& personal.find("Loading mod: OK (" + std::string(requiredMod) + ")") == std::string::npos;
							};
							ASSERT_TRUE(waitReplacement([&]()
							{
								return replacementHost.gameplayOutcomes == retryOutcomes
									&& retryFinished(firstRetryMatch, firstPersonal) && retryFinished(secondRetryMatch, secondPersonal)
									&& restored(modSettings, original) && restored(secondModSettings, secondOriginal);
							}, 120));
							ASSERT_NE(readLog(secondPersonal).find("Loading mod: OK (" + guiPrivateRoot + ")"), std::string::npos);
							ASSERT_NE(readLog(secondPersonal).find("Loading mod: OK (" + guiPrivateSubmod + ")"), std::string::npos);
							ASSERT_FALSE(fs::exists(firstDataHome / "vcmi" / "lan-mod-archives"));
							ASSERT_FALSE(fs::exists(secondUserData / "Mods" / cachedRootId));
							ASSERT_EQ(ModArchiveDigest::sha256File(privateDefinition), privateDefinitionHash);
							ASSERT_EQ(ModArchiveDigest::sha256File(privateSubmodDefinition), privateSubmodHash);
							const auto finalArchive = LanModArchiveCache::findVerifiedArchive(
								secondUserData, cachedRootId, cachedOffer->second.sha256);
							ASSERT_EQ(finalArchive, retained);
							ASSERT_EQ(fs::last_write_time(*finalArchive), *guiArchiveWriteTimeAfterJoin);
							ASSERT_EQ(readLog(replacementLog).find("LAN archive payload:"), std::string::npos);
							RecordProperty(freshDownloadMatch ? "guiFreshDownloadHostLossReplacementMatchCompleted"
								: "guiRepeatHostLossReplacementMatchCompleted", "passed");
							RecordProperty(freshDownloadMatch ? "guiFreshDownloadHostLossRejoinedZeroPayload"
								: "guiRepeatHostLossRejoinedZeroPayload", "passed");
						}
					}
					else
					{
						std::optional<int3> objective;
						for(const auto & object : host.activeGameState->getMap().getObjects())
						{
							if(!object || object->ID != Obj::RESOURCE)
								continue;
							const auto target = hostHero->convertFromVisitablePos(object->visitablePos());
							if(target.z == origin.z && std::abs(target.x - origin.x) <= 1
								&& std::abs(target.y - origin.y) <= 1 && target != origin)
							{
								ASSERT_FALSE(objective.has_value());
								objective = target;
							}
						}
						ASSERT_TRUE(objective.has_value());
						MoveHero collect({*objective}, EPathfindingLayer::LAND, hostHero->id, false);
						collect.player = winner;
						collect.requestID = 4;
						std::map<PlayerColor, bool> expectedOutcomes;
						for(const auto color : host.completedGameplayTurns)
							expectedOutcomes.emplace(color, color == winner);
						// The replacement client truncates the default log on startup.
						// Keep the live Linux log descriptors writing to separate files.
						const auto firstMatchLog = firstLogs / "LAN_match_log.txt";
						const auto secondMatchLog = secondLogs / "LAN_match_log.txt";
						const auto firstPersonalLog = firstLogs / "VCMI_Client_log.txt";
						const auto secondPersonalLog = secondLogs / "VCMI_Client_log.txt";
						ASSERT_FALSE(fs::exists(firstMatchLog));
						ASSERT_FALSE(fs::exists(secondMatchLog));
						ASSERT_NO_THROW(fs::rename(firstPersonalLog, firstMatchLog));
						ASSERT_NO_THROW(fs::rename(secondPersonalLog, secondMatchLog));
						host.peer->sendPack(collect);

						const auto readLog = [](const fs::path & path)
						{
							std::ifstream input(path);
							return std::string((std::istreambuf_iterator<char>(input)),
								std::istreambuf_iterator<char>());
						};
						const auto resultAndRestart = [](const std::string & output)
						{
							return output.find("Scenario result screen opened: defeat") != std::string::npos
								&& output.find("Restarted client with personal mods, process ID:") != std::string::npos;
						};
						const auto personalStarted = [](const std::string & output)
						{
							return output.find("Initialization of VCMI (together):") != std::string::npos;
						};
						std::string firstMatchOutput, secondMatchOutput;
						std::string firstPersonalOutput, secondPersonalOutput;
						// The production defeat-screen callback must initiate both
						// reloads; no manual process termination or restart.
						network->getContext().restart();
						const auto resultDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
						while(std::chrono::steady_clock::now() < resultDeadline)
						{
							network->getContext().run_for(std::chrono::milliseconds(50));
							firstMatchOutput = readLog(firstMatchLog);
							secondMatchOutput = readLog(secondMatchLog);
							firstPersonalOutput = readLog(firstPersonalLog);
							secondPersonalOutput = readLog(secondPersonalLog);
							if(host.gameplayOutcomes == expectedOutcomes
								&& resultAndRestart(firstMatchOutput) && resultAndRestart(secondMatchOutput)
								&& personalStarted(firstPersonalOutput) && personalStarted(secondPersonalOutput)
								&& restored(modSettings, original) && restored(secondModSettings, secondOriginal))
								break;
							std::this_thread::sleep_for(std::chrono::milliseconds(100));
						}
						ASSERT_EQ(host.gameplayOutcomes, expectedOutcomes);
						ASSERT_TRUE(resultAndRestart(firstMatchOutput)) << "Installed GUI did not show defeat and initiate personal reload";
						ASSERT_TRUE(resultAndRestart(secondMatchOutput)) << "Cached GUI did not show defeat and initiate personal reload";
						ASSERT_TRUE(personalStarted(firstPersonalOutput)) << "Installed GUI did not initialize personal resources after the match";
						ASSERT_TRUE(personalStarted(secondPersonalOutput)) << "Cached GUI did not initialize personal resources after the match";
						for(const auto * output : {&firstPersonalOutput, &secondPersonalOutput})
						{
							EXPECT_EQ(output->find("Loading mod: OK (" + std::string(requiredMod) + ")"), std::string::npos);
							EXPECT_EQ(output->find("Loading mod: OK (" + cachedRootId + ")"), std::string::npos);
							EXPECT_EQ(output->find("Loading mod: OK (" + cachedSubmodId + ")"), std::string::npos);
							EXPECT_EQ(output->find("Rejoining selected LAN host after mod preset relaunch"), std::string::npos);
						}
						ASSERT_TRUE(restored(modSettings, original))
							<< "First GUI did not restore its personal preset on match completion";
						ASSERT_TRUE(restored(secondModSettings, secondOriginal))
							<< "Cached GUI did not restore its personal preset on match completion";
						ASSERT_NE(secondPersonalOutput.find("Loading mod: OK (" + guiPrivateRoot + ")"), std::string::npos);
						ASSERT_NE(secondPersonalOutput.find("Loading mod: OK (" + guiPrivateSubmod + ")"), std::string::npos);
						ASSERT_EQ(ModArchiveDigest::sha256File(privateDefinition), privateDefinitionHash);
						ASSERT_EQ(ModArchiveDigest::sha256File(privateSubmodDefinition), privateSubmodHash);
						ASSERT_TRUE(LanModArchiveCache::findVerifiedArchive(secondUserData, cachedRootId,
							cachedOffer->second.sha256));
						ASSERT_TRUE(guiArchivePayloadAfterJoin.has_value());
						ASSERT_EQ(hostPayloadBytes(), *guiArchivePayloadAfterJoin)
							<< "Gameplay or personal reload requested additional host archives";
						if(freshDownloadMatch)
							RecordProperty("guiFreshDownloadCompletedMatch", "passed");
						RecordProperty("guiNoArchivePayloadDuringMatch", "passed");
						RecordProperty("guiDownloadedGuestCompletedMatch", "passed");
						RecordProperty("guiBothGuestsReloadedPersonalResourcesAfterMatch", "passed");
					}
				}
				else
				{
					EXPECT_EQ(::kill(-guiGroup, 0), 0)
						<< "First GUI client exited after the host started the game";
					EXPECT_EQ(::kill(-secondGuiGroup, 0), 0)
						<< "Second GUI process group exited after the host started the game";
				}
			}
		}


		// For a custom map, still exercise normal socket loss. The generated
		// match must instead restore both presets without a forced disconnect.
		if(guiJoined && secondGuiJoined && std::getenv("VCMI_LAN_TEST_START_MAP"))
		{
			if(!generatedGuiMatch)
			{
				LobbyClientDisconnected leaving;
				leaving.clientId = host.peer->connectionID;
				host.peer->sendPack(leaving);
			}

			bool restoredFirst = false;
			bool restoredSecond = false;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
			while((!restoredFirst || !restoredSecond) && std::chrono::steady_clock::now() < deadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(50));
				restoredFirst = restored(modSettings, original);
				restoredSecond = restored(secondModSettings, secondOriginal);
				if(!restoredFirst || !restoredSecond)
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
			}
			EXPECT_TRUE(restoredFirst) << "First GUI did not restore its personal preset after LAN host disconnect";
			EXPECT_TRUE(restoredSecond) << "Cached-mod GUI did not restore its personal preset after LAN host disconnect";
			EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(
				secondUserData, cachedRootId, cachedOffer->second.sha256))
				<< "LAN disconnect must preserve the previously verified host package";
			EXPECT_FALSE(fs::exists(secondUserData / "Mods" / cachedRootId))
				<< "LAN disconnect must not install the cached host mod over personal files";
		}
		else if(guiJoined && secondGuiJoined)
		{
			// With both real GUI guests registered, kill the cached guest and
			// drop the host transport while the installed-only guest is still
			// running. Verify live lobby rollback before any manual recovery.
			const auto terminate = [](pid_t & pid)
			{
				if(pid <= 0)
					return;
				::kill(pid, SIGKILL);
				int status = 0;
				while(::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
				pid = -1;
			};
			ASSERT_EQ(::kill(-secondGuiGroup, SIGKILL), 0);
			secondGuiGroup = -1;
			const auto restartedLog = firstCacheHome / "vcmi" / "VCMI_Client_log.txt";
			ASSERT_FALSE(fs::exists(restartedLog));
			// A paused server keeps TCP open: the production lobby timeout must
			// initiate recovery without a FIN or an explicit disconnect packet.
			pid_t silentLobbyPid = -1;
			if(const char * silentHost = std::getenv("VCMI_LAN_TEST_SILENT_HOST_PID"))
			{
				silentLobbyPid = static_cast<pid_t>(std::stol(silentHost));
				ASSERT_GT(silentLobbyPid, 1);
				ASSERT_EQ(::kill(silentLobbyPid, SIGSTOP), 0);
			}
			else
				host.connection->close();
			const auto resumeLobbyHost = vstd::makeScopeGuard([&](){ if(silentLobbyPid > 1) ::kill(silentLobbyPid, SIGCONT); });
			bool originalExited = false;
			int originalStatus = 0;
			std::string restartedOutput;
			std::string originalOutput;
			const auto lostHostDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(silentLobbyPid > 1 ? 250 : 90);
			while(std::chrono::steady_clock::now() < lostHostDeadline)
			{
				network->getContext().restart();
				network->getContext().run_for(std::chrono::milliseconds(100));
				if(guiPid > 0 && ::waitpid(guiPid, &originalStatus, WNOHANG) == guiPid)
				{
					originalExited = true;
					guiPid = -1;
				}
				std::ifstream previous(sandbox / "VCMI_Client_log.txt");
				originalOutput.assign(std::istreambuf_iterator<char>(previous), std::istreambuf_iterator<char>());
				std::ifstream restarted(restartedLog);
				restartedOutput.assign(std::istreambuf_iterator<char>(restarted), std::istreambuf_iterator<char>());
				if(originalExited && restored(modSettings, original)
					&& originalOutput.find("Restarted client with personal mods, process ID:") != std::string::npos
					&& restartedOutput.find("Initialization of VCMI (together):") != std::string::npos)
					break;
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			}
			EXPECT_TRUE(restored(modSettings, original))
				<< "Live GUI guest did not restore its personal preset after host transport loss in the lobby";
			if(silentLobbyPid > 1)
			{
				EXPECT_NE(originalOutput.find("TCP receive inactivity timeout; closing connection"), std::string::npos)
					<< "Lobby rollback must be triggered by receive inactivity, not TCP closure";
				EXPECT_EQ(::kill(silentLobbyPid, 0), 0);
			}
			EXPECT_TRUE(originalExited && WIFEXITED(originalStatus) && WEXITSTATUS(originalStatus) == 0)
				<< "The old GUI client did not exit cleanly for the personal preset reload";
			const auto lobbyRestored = originalOutput.find("LAN lobby disconnected; restored personal mod preset");
			ASSERT_NE(lobbyRestored, std::string::npos);
			const auto personalRestart = originalOutput.find("Restarted client with personal mods, process ID:");
			ASSERT_NE(personalRestart, std::string::npos)
				<< "The live client did not initiate its own personal-preset restart";
			EXPECT_LT(lobbyRestored, personalRestart);
			EXPECT_NE(restartedOutput.find("Initialization of VCMI (together):"), std::string::npos)
				<< "The automatically restarted GUI did not finish loading the personal preset";
			EXPECT_EQ(restartedOutput.find("Loading mod: OK (" + std::string(requiredMod) + ")"), std::string::npos);
			EXPECT_EQ(restartedOutput.find("Loading mod: OK (" + cachedRootId + ")"), std::string::npos);

			// Only the guest deliberately killed above needs a manual crash-recovery launch.
			pid_t recoveredSecondPid = ::fork();
			if(recoveredSecondPid == 0)
			{
				::setenv("XDG_CONFIG_HOME", secondConfigRoot.c_str(), 1);
				::setenv("XDG_DATA_HOME", secondDataHome.c_str(), 1);
				::setenv("XDG_CACHE_HOME", secondCacheHome.c_str(), 1);
				::setenv("SDL_VIDEODRIVER", "dummy", 1);
				::setenv("SDL_AUDIODRIVER", "dummy", 1);
				::execl(executable.c_str(), executable.c_str(), "--headless", "--nointro",
					static_cast<char *>(nullptr));
				::_exit(127);
			}
			ASSERT_GT(recoveredSecondPid, 0);
			const auto stopRecoveredSecond = vstd::makeScopeGuard([&](){ terminate(recoveredSecondPid); });
			for(int attempt = 0; attempt < 120 && !restored(secondModSettings, secondOriginal); ++attempt)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			EXPECT_TRUE(restored(modSettings, original)) << "First GUI client did not retain its restored personal preset";
			EXPECT_TRUE(restored(secondModSettings, secondOriginal))
				<< "Second crashed GUI client did not recover its distinct personal preset";
			EXPECT_TRUE(LanModArchiveCache::findVerifiedArchive(
				secondUserData, cachedRootId, cachedOffer->second.sha256))
				<< "Crash recovery discarded a valid host package needed by the next LAN match";
			EXPECT_FALSE(fs::exists(secondUserData / "Mods" / cachedRootId))
				<< "Recovery wrote cached content into the user's installed mod directory";
		}
		// Generated-map mode requires a complete match and exact restoration;
		// custom-map mode proves startup and disconnect, not match completion.
	}
#endif

	network->stop();
}
