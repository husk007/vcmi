/*
 * NetworkDiscovery.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */

#include "StdInc.h"
#include "NetworkDiscovery.h"
#include "NetworkInterface.h"
#include "NetworkDiscoveryProtocol.h"

ServerDiscovery::ServerDiscovery(NetworkContext & context, ServerDiscoveryCallback observer,
	boost::asio::ip::udp::endpoint discoveryEndpoint)
	: context(context), observer(std::move(observer)), discoveryEndpoint(std::move(discoveryEndpoint))
{
}

ServerDiscovery::~ServerDiscovery() = default;

void ServerDiscovery::abort()
{
	active = false;
	boost::asio::post(context, [self = shared_from_this()]()
	{
		self->stopOnContext();
	});
}

void ServerDiscovery::stopOnContext()
{
	if(sendTimer)
	{
#if BOOST_VERSION >= 108700
		sendTimer->cancel();
#else
		boost::system::error_code ec;
		sendTimer->cancel(ec);
#endif
		sendTimer.reset();
	}
	if(socket)
	{
		boost::system::error_code ec;
		socket->close(ec);
		socket.reset();
	}
}

void ServerDiscovery::start()
{
	if(active.exchange(true))
		return;
	boost::asio::post(context, [self = shared_from_this()]()
	{
		if(!self->active || self->socket)
			return;
		using Udp = boost::asio::ip::udp;
		self->socket = std::make_shared<Udp::socket>(self->context);
		boost::system::error_code error;
		self->socket->open(Udp::v4(), error);
		if(!error)
			self->socket->set_option(boost::asio::socket_base::broadcast(true), error);
		if(!error)
			self->socket->bind(Udp::endpoint(Udp::v4(), 0), error);
		if(error)
		{
			logGlobal->warn("LAN discovery startup failed: %s", error.message());
			self->active = false;
			self->stopOnContext();
			return;
		}
		self->discoveredServers.clear();
		self->sendTimer = std::make_shared<boost::asio::steady_timer>(self->context);
		self->asyncReceive();
		self->sendProbes();
	});
}

void ServerDiscovery::asyncReceive()
{
	if(!active || !socket)
		return;
	using Udp = boost::asio::ip::udp;
	auto recvBuf = std::make_shared<std::array<char, 1024>>();
	auto senderEndpoint = std::make_shared<Udp::endpoint>();
	std::weak_ptr<Udp::socket> sourceSocket = socket;
	socket->async_receive_from(boost::asio::buffer(*recvBuf), *senderEndpoint,
		[weakSelf = weak_from_this(), sourceSocket, recvBuf, senderEndpoint](const boost::system::error_code & ec, std::size_t len)
		{
			const auto self = weakSelf.lock();
			const auto receivedOn = sourceSocket.lock();
			if(!self || !receivedOn || receivedOn != self->socket || !self->active || ec == boost::asio::error::operation_aborted || ec == boost::asio::error::bad_descriptor)
				return;
			if(!ec && len > 0)
			{
				const std::string_view resp(recvBuf->data(), len);
				if(const auto reply = LanModDiscovery::parseReply(resp))
				{
					DiscoveredServer server{senderEndpoint->address().to_string(), reply->port, reply->supportsModPreview};
					const auto serverKey = std::make_pair(server.address, server.port);
					const auto now = std::chrono::steady_clock::now();
					auto [known, inserted] = self->discoveredServers.try_emplace(serverKey,
						DiscoveryEntry{server.lanModSyncPreview, now});
					known->second.lastSeen = now;
					const bool retainedPreview = LanModDiscovery::retainPreviewCapability(known->second.supportsPreview, server.lanModSyncPreview);
					if(inserted || retainedPreview != known->second.supportsPreview)
					{
						known->second.supportsPreview = retainedPreview;
						server.lanModSyncPreview = retainedPreview;
						logGlobal->info("Discovered server: %s:%d", server.address, server.port);
						self->observer(server);
					}
				}
			}
			self->asyncReceive();
		});
}

void ServerDiscovery::sendProbes()
{
	if(!active || !socket || !sendTimer)
		return;

	const auto now = std::chrono::steady_clock::now();
	for(auto it = discoveredServers.begin(); it != discoveredServers.end();)
	{
		if(now - it->second.lastSeen < serverExpiry)
		{
			++it;
			continue;
		}
		const DiscoveredServer expired{it->first.first, it->first.second, it->second.supportsPreview, false};
		it = discoveredServers.erase(it);
		observer(expired);
	}
	// Both probes retain their exact wire format and buffers until send completion.
	for(const auto probe : {LanModDiscovery::previewProbe, LanModDiscovery::legacyProbe})
	{
		auto message = std::make_shared<std::string>(probe);
		socket->async_send_to(boost::asio::buffer(*message), discoveryEndpoint,
			[message](const boost::system::error_code & error, std::size_t)
			{
				if(error && error != boost::asio::error::operation_aborted && error != boost::asio::error::bad_descriptor)
					logGlobal->warn("LAN discovery send failed: %s", error.message());
			});
	}

	std::weak_ptr<boost::asio::steady_timer> sourceTimer = sendTimer;
	sendTimer->expires_after(std::chrono::seconds(1));
	sendTimer->async_wait([weakSelf = weak_from_this(), sourceTimer](const boost::system::error_code & error)
	{
		const auto self = weakSelf.lock();
		const auto timer = sourceTimer.lock();
		if(!error && self && timer && timer == self->sendTimer && self->active)
			self->sendProbes();
	});
}

bool ServerDiscovery::probeHostPreview(const std::string & host, std::uint16_t tcpPort, std::uint16_t discoveryPort)
{
	if(host.empty() || tcpPort == 0 || discoveryPort == 0)
		return false;

	try
	{
		NetworkContext probeContext;
		using Udp = boost::asio::ip::udp;
		boost::system::error_code error;
		Udp::resolver resolver(probeContext);
		const auto endpoints = resolver.resolve(Udp::v4(), host, std::to_string(discoveryPort), error);
		if(error || endpoints.empty())
			return false;
		const auto target = endpoints.begin()->endpoint();
		const Udp::endpoint directTarget(target.address(), tcpPort);

		Udp::socket socket(probeContext);
		socket.open(Udp::v4(), error);
		if(error)
			return false;
		socket.bind(Udp::endpoint(Udp::v4(), 0), error);
		if(error)
			return false;

		std::array<char, 128> responseBuffer{};
		Udp::endpoint responseSender;
		bool supportsPreview = false;
		std::function<void()> receiveNext;
		receiveNext = [&]()
		{
			socket.async_receive_from(boost::asio::buffer(responseBuffer), responseSender,
				[&](const boost::system::error_code & receiveError, std::size_t size)
				{
					// An ICMP port-unreachable reply can reach this socket on Windows
					// while the other discovery endpoint is still responding.
					if(receiveError == boost::asio::error::connection_reset || receiveError == boost::asio::error::connection_refused)
					{
						receiveNext();
						return;
					}
					if(receiveError)
						return;
					if(responseSender == target || responseSender == directTarget)
					{
						const auto response = LanModDiscovery::parseReply(std::string_view(responseBuffer.data(), size));
						if(response && response->supportsModPreview && response->port == tcpPort)
						{
							supportsPreview = true;
							return;
						}
					}
					// A legacy or unrelated UDP reply must not hide a later opt-in response.
					receiveNext();
				});
		};
		receiveNext();

		const std::string message(LanModDiscovery::previewProbe);
		// Retry a lost discovery datagram without extending the join preview deadline.
		for(int attempt = 0; attempt < 2 && !supportsPreview; ++attempt)
		{
			// The fixed discovery port may belong to another lobby on this host.
			// Probe the selected TCP port over UDP as well, retaining the legacy discovery path.
			socket.send_to(boost::asio::buffer(message), target, 0, error);
			bool sent = !error;
			if(directTarget != target)
			{
				socket.send_to(boost::asio::buffer(message), directTarget, 0, error);
				sent = sent || !error;
			}
			if(!sent)
				break;
			probeContext.restart();
			probeContext.run_for(std::chrono::milliseconds(125));
		}

		socket.cancel(error);
		probeContext.restart();
		probeContext.poll();
		return supportsPreview;
	}
	catch(const std::exception & e)
	{
		logGlobal->warn("Direct LAN preview capability probe failed: %s", e.what());
		return false;
	}
}

std::vector<std::string> ServerDiscovery::ipAddresses()
{
    std::vector<std::string> addresses;

    try
	{
        boost::asio::io_context io;
        boost::asio::ip::udp::socket socket(io);

        socket.connect({
            boost::asio::ip::make_address("8.8.8.8"), 53
        });

        auto addr = socket.local_endpoint().address();
        if (addr.is_v4())
            addresses.push_back(addr.to_string());
    }
    catch (const std::exception& e)
	{
        logGlobal->error("IP address retrieval error: %s", e.what());
    }

    return addresses;
}

ServerDiscoveryListener::ServerDiscoveryListener(NetworkContext & context, IServerDiscoveryAnnouncer & announcer, uint16_t port)
	: context(context), announcer(announcer), port(port)
{
}

ServerDiscoveryListener::~ServerDiscoveryListener()
{
	stop();
}

void ServerDiscoveryListener::start()
{
	if(socket)
		return;

	boost::asio::ip::udp::endpoint listenEndpoint(boost::asio::ip::udp::v4(), port);

	try
	{
		socket = std::make_shared<boost::asio::ip::udp::socket>(context, listenEndpoint);
	}
	catch(const boost::system::system_error & e)
	{
		if(e.code() == boost::asio::error::address_in_use)
		{
			logGlobal->warn("ServerDiscoveryListener: port %d already in use, skipping", port);
			return;
		}
		throw;
	}
	asyncReceive();
}

void ServerDiscoveryListener::stop()
{
	if(socket)
	{
		boost::system::error_code ec;
		socket->close(ec);
		socket.reset();
	}
}

void ServerDiscoveryListener::asyncReceive()
{
	auto self = shared_from_this();
	auto socketPtr = socket;
	if(!socketPtr)
		return;

	socketPtr->async_receive_from(
		boost::asio::buffer(recvBuffer),
		remoteEndpoint,
		[self, socketPtr, this](const boost::system::error_code & ec, std::size_t len)
		{
			if(ec == boost::asio::error::operation_aborted)
				return;

			if(!ec && len > 0)
			{
				std::string msg(recvBuffer.data(), recvBuffer.data() + len);

				if(self->announcer.isInLobby())
				{
					// Extended replies are sent only to a client explicitly asking
					// for preview capability; old clients always get the old format.
					const std::string response = LanModDiscovery::replyForProbe(msg, self->announcer.getPort());
					if(!response.empty())
						socketPtr->send_to(boost::asio::buffer(response), remoteEndpoint);
				}
			}

			self->asyncReceive();
		}
	);
}
