/*
 * NetworkHandler.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "NetworkHandler.h"

#include "NetworkServer.h"
#include "NetworkConnection.h"
#include "NetworkDiscovery.h"

std::unique_ptr<INetworkHandler> INetworkHandler::createHandler()
{
	return std::make_unique<NetworkHandler>();
}

NetworkHandler::NetworkHandler()
	: context(std::make_unique<NetworkContext>())
{}

std::unique_ptr<INetworkServer> NetworkHandler::createServerTCP(INetworkServerListener & listener)
{
	return std::make_unique<NetworkServer>(listener, *context);
}

NetworkContext & NetworkHandler::getContext()
{
	return *context;
}

std::shared_ptr<INetworkConnection> NetworkHandler::createAsyncConnection(INetworkConnectionListener & listener)
{
	auto loopbackConnection = std::make_shared<InternalConnection>(listener, *context);
	loopbackConnection->connectTo(loopbackConnection);
	return loopbackConnection;
}

void NetworkHandler::connectToRemote(INetworkClientListener & listener, const std::string & host, uint16_t port,
	std::chrono::milliseconds timeout)
{
	const bool bounded = timeout > std::chrono::milliseconds::zero();
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	boost::asio::post(*context, [this, &listener, host, port, bounded, deadline]()
	{
		auto socket = std::make_shared<NetworkSocket>(*context);
		auto resolver = std::make_shared<boost::asio::ip::tcp::resolver>(*context);
		auto timer = std::make_shared<NetworkTimer>(*context);
		auto completed = std::make_shared<bool>(false);
		const auto expired = [bounded, deadline]()
		{
			return bounded && std::chrono::steady_clock::now() >= deadline;
		};
		// All completion paths run on the network context. Late resolve/connect
		// callbacks must not reach a listener that has already started a retry.
		const auto fail = [this, &listener, socket, resolver, timer, completed, bounded](const std::string & message)
		{
			if(*completed)
				return;
			*completed = true;
			boost::system::error_code ignored;
			timer->cancel(ignored);
			resolver->cancel();
			socket->close(ignored);
			if(bounded)
				pendingBoundedConnects.erase(&listener);
			listener.onConnectionFailed(message);
		};
		if(bounded)
			pendingBoundedConnects[&listener] = [fail]() { fail("TCP connection cancelled"); };
		if(expired())
		{
			fail("TCP connection timed out");
			return;
		}
		if(bounded)
		{
			timer->expires_at(deadline);
			timer->async_wait([fail](const boost::system::error_code & error)
			{
				if(!error)
					fail("TCP connection timed out");
			});
		}
		resolver->async_resolve(host, std::to_string(port),
			[this, &listener, socket, resolver, timer, completed, bounded, expired, fail](const boost::system::error_code & error,
				const boost::asio::ip::tcp::resolver::results_type & endpoints)
			{
				if(*completed)
					return;
				if(expired())
				{
					fail("TCP connection timed out");
					return;
				}
				if(error)
				{
					fail(error.message());
					return;
				}

				boost::asio::async_connect(*socket, endpoints,
					[this, &listener, socket, timer, completed, bounded, expired, fail](const boost::system::error_code & error,
						const boost::asio::ip::tcp::endpoint &)
					{
						if(*completed)
							return;
						if(expired())
						{
							fail("TCP connection timed out");
							return;
						}
						if(error)
						{
							fail(error.message());
							return;
						}
						*completed = true;
						boost::system::error_code ignored;
						timer->cancel(ignored);
						if(bounded)
							pendingBoundedConnects.erase(&listener);
						auto connection = std::make_shared<NetworkConnection>(listener, socket, *context);
						connection->start();
						listener.onConnectionEstablished(connection);
					});
			});
	});
}

void NetworkHandler::cancelRemoteConnect(INetworkClientListener & listener)
{
	boost::asio::post(*context, [this, &listener]()
	{
		const auto pending = pendingBoundedConnects.find(&listener);
		if(pending == pendingBoundedConnects.end())
			return;
		// The failure callback removes its entry before notifying the listener.
		auto cancel = pending->second;
		cancel();
	});
}

void NetworkHandler::run()
{
	boost::asio::executor_work_guard<decltype(context->get_executor())> work{context->get_executor()};
	context->run();
}

void NetworkHandler::createTimer(INetworkTimerListener & listener, std::chrono::milliseconds duration)
{
	auto timer = std::make_shared<NetworkTimer>(*context, duration);
	timer->async_wait([&listener, timer](const boost::system::error_code& error){
		if (!error)
			listener.onTimer();
	});
}

std::shared_ptr<IServerDiscovery> NetworkHandler::createServerDiscovery(ServerDiscoveryCallback listener)
{
	return std::make_shared<ServerDiscovery>(*context, std::move(listener));
}

std::shared_ptr<IServerDiscoveryListener> NetworkHandler::createServerDiscoveryListener(IServerDiscoveryAnnouncer & announcer, uint16_t port)
{
	return std::make_shared<ServerDiscoveryListener>(*context, announcer, port);
}

void NetworkHandler::createInternalConnection(INetworkClientListener & listener, INetworkServer & server)
{
	auto localConnection = std::make_shared<InternalConnection>(listener, *context);

	server.receiveInternalConnection(localConnection);

	boost::asio::post(*context, [&listener, localConnection](){
		listener.onConnectionEstablished(localConnection);
	});
}

void NetworkHandler::stop()
{
	context->stop();
}
