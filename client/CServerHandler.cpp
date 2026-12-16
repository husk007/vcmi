/*
 * CServerHandler.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "CServerHandler.h"

#include "CPlayerInterface.h"
#include "Client.h"
#include "GameChatHandler.h"
#include "GameEngine.h"
#include "GameInstance.h"
#include "LobbyClientNetPackVisitors.h"
#include "ServerRunner.h"
#include "Discord.h"

#include "globalLobby/GlobalLobbyClient.h"
#include "globalLobby/GlobalLobbyRoomWindow.h"

#include "gui/WindowHandler.h"

#include "lobby/CSelectionBase.h"
#include "lobby/CLobbyScreen.h"
#include "lobby/CBonusSelection.h"

#include "netlag/NetworkLagCompensator.h"
#include "replay/GameplayReplayer.h"

#include "render/SDL_Extensions.h"

#include "media/CMusicHandler.h"
#include "media/IVideoPlayer.h"

#include "mainmenu/CMainMenu.h"
#include "mainmenu/CPrologEpilogVideo.h"
#include "mainmenu/CHighScoreScreen.h"

#include "windows/InfoWindows.h"
#include "windows/GUIClasses.h"
#include "widgets/Buttons.h"

#include "../lib/CConfigHandler.h"
#include "../lib/GameLibrary.h"
#include "../lib/texts/CGeneralTextHandler.h"
#include "../lib/ConditionalWait.h"
#include "../lib/CThreadHelper.h"
#include "../lib/StartInfo.h"
#include "../lib/TurnTimerInfo.h"
#include "../lib/VCMIDirs.h"
#include "../lib/campaign/CampaignState.h"
#include "../lib/gameState/CGameState.h"
#include "../lib/gameState/HighScore.h"
#include "../lib/CPlayerState.h"
#include "../lib/mapping/CMap.h"
#include "../lib/mapping/CMapInfo.h"
#include "../lib/mapObjects/CGTownInstance.h"
#include "../lib/mapObjects/MiscObjects.h"
#include "../lib/modding/CModHandler.h"
#include "../lib/modding/ModIncompatibility.h"
#include "../lib/modding/LanModArchiveCache.h"
#include "../lib/modding/LanModPackageStage.h"
#include "../lib/modding/LanRelaunchToken.h"
#include "../lib/modding/LanRelaunchSupport.h"
#include "../lib/network/NetworkDiscovery.h"

#include <fstream>
#include "../lib/rmg/CMapGenOptions.h"
#include "../lib/serializer/GameConnection.h"
#include "../lib/UnlockGuard.h"

#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/uuid/uuid_generators.hpp>

#include <vcmi/events/EventBus.h>

// The LAN preset is already restored on disk. Exit the old asset-loading process
// through the GUI loop, then launch the normal client with no rejoin token.
void CServerHandler::restartAfterRestoringLanMods()
{
	if(!ENGINE || !LIBRARY || !LIBRARY->modh)
		return;
#if defined(VCMI_LAN_RELAUNCH_SUPPORTED)
	LIBRARY->modh->requestLanRestoreRelaunch();
	ENGINE->dispatchMainThread([]()
	{
		GAME->onShutdownRequested(false);
	});
#else
	CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanRestoreRestartRequired"), {});
#endif
}


// Continue LAN Join on the next GUI frame after the player has approved
// the host packages. A network-chunk callback must not initiate a relaunch.
void CServerHandler::showLanArchiveReadyForJoin(const std::string & fingerprint, std::size_t preparedCount, bool autoJoin)
{
	if(!ENGINE)
		return;

	std::string message = LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadDone")
		+ " (" + std::to_string(preparedCount) + ")";
	for(const auto & room : ENGINE->windows().findWindows<GlobalLobbyRoomWindow>())
	{
		if(!room->matchesLanArchiveOffer(fingerprint))
			continue;

		// The host can change mods or fill its last seat during a long download.
		// Recheck the live lobby before touching the player's preset or restarting.
		std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
		ENGINE->dispatchMainThread([this, weakRoom, fingerprint, autoJoin]()
		{
			auto openRoom = weakRoom.lock();
			if(!ENGINE || !openRoom || !openRoom->matchesLanArchiveOffer(fingerprint))
				return;
			if(getState() != EClientState::NONE || networkConnection)
			{
				openRoom->resetLanArchiveProgress(fingerprint, false, autoJoin);
				return;
			}
			// Keep the verified offer ready for manual Join if a modal covers
			// the preview. Join still requests a fresh host preview before mounting.
			if(!openRoom->approvePreparedLanJoin(fingerprint))
				return;
			logNetwork->info("LAN verified archives ready for fresh preview");
			if(!autoJoin)
			{
				logNetwork->info("LAN archives prepared without join approval; waiting for manual join");
				// Refresh cache badges and live seat availability without granting Join.
				// Keep the in-memory approval if it could not be persisted.
				const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
				if(!ENGINE->windows().isTopWindow(openRoom.get())
					|| !LanModArchiveCache::hasApprovedHostOffer(userData, fingerprint))
					return;
				const auto address = serverHostname;
				const auto port = serverPort;
				auto join = onLobbyPreviewJoin;
				ENGINE->windows().popWindows(1);
				const bool supportsPreview = ServerDiscovery::probeHostPreview(address, port);
				logNetwork->info("LAN prepare-only requesting read-only lobby preview");
				startLobbyPreview(address, port, std::move(join), supportsPreview);
				return;
			}
			// A full room can be refreshed after prepare-only, but never joined
			// automatically just because a seat became available.
			if(!openRoom->allowsPreparedLanJoin())
			{
				logNetwork->info("LAN archives prepared in full room; waiting for manual refresh");
				return;
			}
			if(!ENGINE->windows().isTopWindow(openRoom.get()))
				return;
			const auto address = serverHostname;
			const auto port = serverPort;
			auto join = onLobbyPreviewJoin;
			ENGINE->windows().popWindows(1);
			const bool supportsPreview = ServerDiscovery::probeHostPreview(address, port);
			logNetwork->info("LAN archive preparation requesting fresh lobby preview");
			startLobbyPreview(address, port, std::move(join), supportsPreview, false, fingerprint, true);
		});
		return;
	}

	CInfoWindow::showInfoDialog(message, {});
}

CServerHandler::~CServerHandler()
{
	if (serverRunner)
		serverRunner->shutdown();
	stopNetwork();

	if (serverRunner)
		serverRunner->wait();
	serverRunner.reset();
	waitForNetworkThread();
}

void CServerHandler::stopNetwork()
{
	networkHandler->stop();
}

void CServerHandler::waitForNetworkThread()
{
	if (threadNetwork.joinable())
	{
		if(threadNetwork.get_id() == std::this_thread::get_id())
			return;

		//ENGINE->interfaceMutex must have been locked by the current thread, otherwise an unlock will cause undefined behavior
		if(ENGINE)
		{
			auto unlockInterface = vstd::makeUnlockGuard(ENGINE->interfaceMutex);
			threadNetwork.join();
		}
		else
		{
			threadNetwork.join();
		}
	}
}

void CServerHandler::endNetwork()
{
	if (client)
		client->endNetwork();
	stopNetwork();
	waitForNetworkThread();
}

CServerHandler::CServerHandler()
	: networkHandler(INetworkHandler::createHandler())
	, lobbyClient(std::make_unique<GlobalLobbyClient>())
	, gameChat(std::make_unique<GameChatHandler>())
	, threadNetwork(&CServerHandler::threadRunNetwork, this)
	, state(EClientState::NONE)
	, serverPort(0)
	, campaignStateToSend(nullptr)
	, screenType(ESelectionScreen::unknown)
	, serverMode(EServerMode::NONE)
	, loadMode(ELoadMode::NONE)
	, hotseatMode(false)
	, battleMode(false)
	, client(nullptr)
{
	uuid = boost::uuids::to_string(boost::uuids::random_generator()());
}

void CServerHandler::threadRunNetwork()
{
	setThreadName("runNetwork");
	logGlobal->info("Starting network thread");
	try {
		networkHandler->run();
	}
	catch (const TerminationRequestedException &)
	{
		// VCMI can run SDL methods on network thread, leading to usage of thread-local storage by SDL
		// Such storage needs to be cleaned up manually for threads that were not created by SDL
		CSDL_Ext::cleanupThreadLocalStorage();
		logGlobal->info("Terminating network thread");
		return;
	}
	CSDL_Ext::cleanupThreadLocalStorage();
	logGlobal->info("Ending network thread");
}

void CServerHandler::resetStateForLobby(EStartMode mode, ESelectionScreen screen, EServerMode newServerMode, const std::vector<std::string> & playerNames)
{
	hostClientId = GameConnectionID::INVALID;
	pendingLanJoinFingerprint.clear();
	onLobbyPreviewJoin = {};
	setState(EClientState::NONE);
	serverMode = newServerMode;
	loadMode = ELoadMode::NONE;
	mapToStart = nullptr;
	// si is replaced below - texts of the previous lobby must not shadow those of the next one
	lobbyTextOverlays.clear();
	hotseatMode = false;
	battleMode = false;
	th = std::make_unique<CStopWatch>();
	logicConnection.reset();
	si = std::make_shared<StartInfo>();
	localPlayerNames.clear();
	si->difficulty = 1;
	si->mode = mode;
	screenType = screen;
	localPlayerNames.clear();
	if(!playerNames.empty()) //if have custom set of player names - use it
		localPlayerNames = playerNames;
	else
	{
		std::string playerName = settings["general"]["playerName"].String();
		if(playerName == "Player")
			playerName = LIBRARY->generaltexth->translate("core.genrltxt.434");
		localPlayerNames.push_back(playerName);
	}

	gameChat->resetMatchState();
	lobbyClient->resetMatchState();
}

GameChatHandler & CServerHandler::getGameChat()
{
	return *gameChat;
}

GlobalLobbyClient & CServerHandler::getGlobalLobby()
{
	return *lobbyClient;
}

INetworkHandler & CServerHandler::getNetworkHandler()
{
	return *networkHandler;
}

void CServerHandler::startLocalServerAndConnect(bool connectToLobby)
{
	logNetwork->trace("\tLocal server startup has been requested");
#ifdef VCMI_MOBILE
	// mobile apps can't spawn separate processes - only thread mode is available
	serverRunner.reset(new ServerThreadRunner());
#else
	if (settings["server"]["useProcess"].Bool())
		serverRunner.reset(new ServerProcessRunner());
	else
		serverRunner.reset(new ServerThreadRunner());
#endif

	auto si = std::make_shared<StartInfo>();

	if (loadMode == ELoadMode::TUTORIAL)
		si->difficulty = static_cast<ui8>(EMapDifficulty::EASY);
	else
		si->difficulty = settings["general"]["lastDifficulty"].Integer();

	logNetwork->trace("\tStarting local server");
	serverRunner->start(loadMode == ELoadMode::MULTI, connectToLobby, si);
	logNetwork->trace("\tConnecting to local server");
	connectToServer(getLocalHostname(), getLocalPort());
	logNetwork->trace("\tWaiting for connection");
}

void CServerHandler::connectToServer(const std::string & addr, const ui16 port)
{
	setState(EClientState::CONNECTING);
	serverHostname = addr;
	serverPort = port;

	if (!isServerLocal())
	{
		Settings remoteAddress = settings.write["server"]["remoteHostname"];
		remoteAddress->String() = addr;

		Settings remotePort = settings.write["server"]["remotePort"];
		remotePort->Integer() = port;

		const bool remoteLanGuest = serverMode == EServerMode::LOCAL && loadMode == ELoadMode::MULTI && !hotseatMode;
		// Bound the connection attempt before the established socket's receive deadline applies.
		networkHandler->connectToRemote(*this, addr, port,
			remoteLanGuest ? std::chrono::seconds(30) : std::chrono::seconds::zero());
	}
	else
	{
		serverRunner->connect(*networkHandler, *this);
	}
}

void CServerHandler::onConnectionFailed(const std::string & errorMessage)
{
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

	// A TCP refusal can happen before either legacy or negotiated registration.
	// Retrying must open a new preview, not replay the previous mod approval.
	bool mayRefreshFailedJoin = !isServerLocal() && serverMode == EServerMode::LOCAL
		&& loadMode == ELoadMode::MULTI && !hotseatMode && !lobbyPreviewAutoJoinAfterRelaunch
		&& (lobbyPreviewMode || onLobbyPreviewJoin || !pendingLanJoinFingerprint.empty());
	pendingLanJoinFingerprint.clear();
	if(getState() == EClientState::CONNECTION_CANCELLED && !isServerLocal() && serverMode == EServerMode::LOCAL)
	{
		finishCancelledRemoteJoin();
		return;
	}
	assert(getState() == EClientState::CONNECTING);

	if (isServerLocal())
	{
		// retry - local server might be still starting up
		logNetwork->debug("\nCannot establish connection. %s. Retrying...", errorMessage);
		networkHandler->createTimer(*this, std::chrono::milliseconds(100));
	}
	else
	{
		// remote server refused connection - show error message
		if(lanArchiveDownloading)
		{
			finishLanArchiveDownload(false);
			return;
		}
		setState(EClientState::NONE);
		if(lobbyPreviewMode || (serverMode == EServerMode::LOCAL && loadMode == ELoadMode::MULTI && !hotseatMode))
		{
			// Both the preview and the subsequent registration use the connecting screen.
			lobbyPreviewMode = false;
			lobbyPreviewCapabilityAdvertised = false;
			lobbyPreviewAutoJoinAfterRelaunch = false;
			lobbyPreviewAutoJoinAfterArchives = false;
			lobbyPreviewArchiveConsentIntent = LanArchiveConsentIntent::NONE;
			lobbyPreviewLocalPreparation.reset();
			lobbyPreviewInstalledOnlyApproval = false;
			lobbyPreviewExpectedHostModsSha256.clear();
			onLobbyPreviewJoin = {};
			if(ENGINE && ENGINE->windows().topWindow<CSimpleJoinScreen>())
				ENGINE->windows().popWindows(1);
		}
		if(loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
		{
			try
			{
				if(LIBRARY->modh->restoreLanSession())
				{
					logNetwork->info("LAN connection failed before registration; restored personal mod preset");
					restartAfterRestoringLanMods();
					return; // Do not open a retry/error dialog while personal resources are being reloaded.
				}
			}
			catch(const std::exception & e)
			{
				mayRefreshFailedJoin = false;
				logNetwork->error("Unable to restore LAN mod preset after failed server connection: %s", e.what());
			}
		}
		else
			mayRefreshFailedJoin = false;
		if(mayRefreshFailedJoin && ENGINE && !settings["session"]["headless"].Bool())
		{
			CInfoWindow::showYesNoDialog(
				LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanConnectionRefreshOffer"), {},
				[this]() { refreshLanLobbyPreview(false); }, []() {});
			logNetwork->info("LAN connection preview refresh offered");
		}
		else
			CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.mainMenu.serverConnectionFailed"), {});
	}
}

void CServerHandler::onTimer()
{
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

	if(getState() == EClientState::CONNECTION_CANCELLED)
	{
		logNetwork->info("Connection aborted by player!");
		serverRunner->wait();
		serverRunner.reset();
		if(loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
		{
			try
			{
				if(LIBRARY->modh->restoreLanSession())
					restartAfterRestoringLanMods();
			}
			catch(const std::exception & e)
			{
				logNetwork->error("Unable to restore LAN mod preset after cancelled local server connection: %s", e.what());
			}
		}
		if (ENGINE && ENGINE->windows().topWindow<CSimpleJoinScreen>() != nullptr)
			ENGINE->windows().popWindows(1);
		return;
	}

	assert(isServerLocal());
	serverRunner->connect(*networkHandler, *this);
}

void CServerHandler::onConnectionEstablished(const NetworkConnectionPtr & netConnection)
{
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

	if(getState() == EClientState::CONNECTION_CANCELLED && !isServerLocal() && serverMode == EServerMode::LOCAL)
	{
		netConnection->close();
		finishCancelledRemoteJoin();
		return;
	}
	assert(getState() == EClientState::CONNECTING);

	networkConnection = netConnection;

	logNetwork->info("Connection established");

	if (serverMode == EServerMode::LOBBY_GUEST)
	{
		// say hello to lobby to switch connection to proxy mode
		getGlobalLobby().sendProxyConnectionLogin(netConnection);
	}

	logicConnection = std::make_shared<GameConnection>(netConnection);
	// Reuse the legacy registration packet, but explicitly mark a temporary
	// archive-only socket. Older servers can still treat this as an opaque UUID.
	logicConnection->uuid = lanArchiveDownloading
		? std::string(LobbyClientConnected::lanArchiveOfferUuidPrefix) + lanArchiveRequestedHostOffer + ":" + uuid
		: uuid;
	if(!lanArchiveDownloading && !pendingLanJoinFingerprint.empty())
		logicConnection->uuid = std::string(LobbyClientConnected::lanJoinUuidPrefix) + pendingLanJoinFingerprint + ":" + uuid;
	pendingLanJoinFingerprint.clear();
	logicConnection->enterLobbyConnectionMode();

	// A silent peer can also stall the preview or registration after TCP connects.
	// Use the same disconnect/rollback path before the guest reaches the lobby.
	setLanPeerReceiveTimeout(std::chrono::minutes(3));

	if(lobbyPreviewMode)
	{
		if(lobbyPreviewCapabilityAdvertised)
		{
			LobbyQueryModSync query;
			sendLobbyPack(query);
		}
		else
		{
			LobbyQueryState query;
			sendLobbyPack(query);
		}
	}
	else
	{
		sendClientConnecting();
	}
}

void CServerHandler::applyPackOnLobbyScreen(CPackForLobby & pack)
{
	ApplyOnLobbyScreenNetPackVisitor visitor(*this, dynamic_cast<CLobbyScreen *>(SEL));
	pack.visit(visitor);
	ENGINE->windows().totalRedraw();
}

std::set<PlayerColor> CServerHandler::getHumanColors()
{
	return clientHumanColors(logicConnection->connectionID);
}

PlayerColor CServerHandler::myFirstColor() const
{
	return clientFirstColor(logicConnection->connectionID);
}

bool CServerHandler::isMyColor(PlayerColor color) const
{
	return isClientColor(logicConnection->connectionID, color);
}

PlayerConnectionID CServerHandler::myFirstId() const
{
	return clientFirstId(logicConnection->connectionID);
}

EClientState CServerHandler::getState() const
{
	return state;
}

void CServerHandler::setState(EClientState newState)
{
	if (newState == EClientState::CONNECTION_CANCELLED && serverRunner != nullptr)
		serverRunner->shutdown();

	state = newState;
}

bool CServerHandler::isServerLocal() const
{
	return serverRunner != nullptr;
}

bool CServerHandler::isHost() const
{
	return logicConnection && hostClientId == logicConnection->connectionID;
}

bool CServerHandler::isGuest() const
{
	return !logicConnection || hostClientId != logicConnection->connectionID;
}

bool CServerHandler::hasRemoteClientInLobby() const
{
	for(const auto & playerEntry : playerNames)
	{
		const auto connectionId = playerEntry.second.connection;
		if(connectionId != GameConnectionID::INVALID && connectionId != hostClientId)
			return true;
	}

	return false;
}

const std::string & CServerHandler::getLocalHostname() const
{
	return settings["server"]["localHostname"].String();
}

ui16 CServerHandler::getLocalPort() const
{
	return settings["server"]["localPort"].Integer();
}

const std::string & CServerHandler::getRemoteHostname() const
{
	return settings["server"]["remoteHostname"].String();
}

ui16 CServerHandler::getRemotePort() const
{
	return settings["server"]["remotePort"].Integer();
}

const std::string & CServerHandler::getCurrentHostname() const
{
	return serverHostname;
}

ui16 CServerHandler::getCurrentPort() const
{
	return serverPort;
}

void CServerHandler::sendClientConnecting() const
{
	LobbyClientConnected lcc;
	lcc.uuid = logicConnection->uuid;
	// Archive downloaders need a connection ID but must not occupy player slots.
	lcc.names = lanArchiveDownloading ? std::vector<std::string>{} : localPlayerNames;
	lcc.mode = si->mode;
	sendLobbyPack(lcc);
}

void CServerHandler::sendClientDisconnecting()
{
	// FIXME: This is workaround needed to make sure client not trying to sent anything to non existed server
	if(getState() == EClientState::DISCONNECTING)
	{
		assert(0);
		return;
	}

	setState(EClientState::DISCONNECTING);
	mapToStart = nullptr;
	if(networkConnection)
	{
		LobbyClientDisconnected lcd;
		lcd.clientId = logicConnection->connectionID;
		logNetwork->info("Connection has been requested to be closed.");
		if(isServerLocal())
		{
			lcd.shutdownServer = true;
			logNetwork->info("Sent closing signal to the server");
		}
		else
		{
			logNetwork->info("Sent leaving signal to the server");
		}
		sendLobbyPack(lcd);
		networkConnection->close();
		networkConnection.reset();
	}
	logicConnection.reset();
	waitForServerShutdown();

	// Leaving the lobby does not call endGameplay(), so restore its LAN preset here.
	// In gameplay, endGameplay() restores only after the client has released its resources.
	if(!client && loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
	{
		try
		{
			if(LIBRARY->modh->restoreLanSession())
				restartAfterRestoringLanMods();
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after leaving multiplayer lobby: %s", e.what());
		}
	}
}

void CServerHandler::setCampaignState(std::shared_ptr<CampaignState> newCampaign)
{
	setState(EClientState::LOBBY_CAMPAIGN);
	LobbySetCampaign lsc;
	lsc.ourCampaign = newCampaign;
	sendLobbyPack(lsc);
}

void CServerHandler::setCampaignMap(CampaignScenarioID mapId) const
{
	if(getState() == EClientState::GAMEPLAY) // FIXME: UI shouldn't sent commands in first place
		return;

	LobbySetCampaignMap lscm;
	lscm.mapId = mapId;
	sendLobbyPack(lscm);
}

void CServerHandler::setCampaignBonus(int bonusId) const
{
	if(getState() == EClientState::GAMEPLAY) // FIXME: UI shouldn't sent commands in first place
		return;

	LobbySetCampaignBonus lscb;
	lscb.bonusId = bonusId;
	sendLobbyPack(lscb);
}

void CServerHandler::setBattleOnlyModeStartInfo(std::shared_ptr<BattleOnlyModeStartInfo> startInfo) const
{
	LobbySetBattleOnlyModeStartInfo lsbomsui;
	lsbomsui.startInfo = startInfo;
	sendLobbyPack(lsbomsui);
}

void CServerHandler::setMapInfo(std::shared_ptr<CMapInfo> to, std::shared_ptr<CMapGenOptions> mapGenOpts) const
{
	LobbySetMap lsm;
	lsm.mapInfo = to;
	lsm.mapGenOpts = mapGenOpts;
	sendLobbyPack(lsm);
}

void CServerHandler::setPlayer(PlayerColor color) const
{
	LobbySetPlayer lsp;
	lsp.clickedColor = color;
	sendLobbyPack(lsp);
}

void CServerHandler::setPlayerName(PlayerColor color, const std::string & name) const
{
	LobbySetPlayerName lspn;
	lspn.color = color;
	lspn.name = name;
	sendLobbyPack(lspn);
}

void CServerHandler::setPlayerHandicap(PlayerColor color, Handicap handicap) const
{
	LobbySetPlayerHandicap lsph;
	lsph.color = color;
	lsph.handicap = handicap;
	sendLobbyPack(lsph);
}

void CServerHandler::setPlayerOption(ui8 what, int32_t value, PlayerColor player) const
{
	LobbyChangePlayerOption lcpo;
	lcpo.what = what;
	lcpo.value = value;
	lcpo.color = player;
	sendLobbyPack(lcpo);
}

void CServerHandler::setDifficulty(int to) const
{
	LobbySetDifficulty lsd;
	lsd.difficulty = to;
	sendLobbyPack(lsd);
}

void CServerHandler::setSimturnsInfo(const SimturnsInfo & info) const
{
	LobbySetSimturns pack;
	pack.simturnsInfo = info;
	sendLobbyPack(pack);
}

void CServerHandler::setTurnTimerInfo(const TurnTimerInfo & info) const
{
	LobbySetTurnTime lstt;
	lstt.turnTimerInfo = info;
	sendLobbyPack(lstt);
}

void CServerHandler::setExtraOptionsInfo(const ExtraOptionsInfo & info) const
{
	LobbySetExtraOptions lseo;
	lseo.extraOptionsInfo = info;
	sendLobbyPack(lseo);
}

void CServerHandler::sendMessage(const std::string & txt) const
{
	std::istringstream readed;
	readed.str(txt);
	std::string command;
	readed >> command;
	if(command == "!passhost")
	{
		std::string id;
		readed >> id;
		if(id.length())
		{
			LobbyChangeHost lch;
			lch.newHostConnectionId = static_cast<GameConnectionID>(std::stoi(id));
			sendLobbyPack(lch);
		}
	}
	else if(command == "!forcep")
	{
		std::string connectedId;
		std::string playerColorId;
		readed >> connectedId;
		readed >> playerColorId;
		if(connectedId.length() && playerColorId.length())
		{
			auto connected = static_cast<PlayerConnectionID>(std::stoi(connectedId));
			auto color = PlayerColor(std::stoi(playerColorId));
			if(color.isValidPlayer() && playerNames.find(connected) != playerNames.end())
			{
				LobbyForceSetPlayer lfsp;
				lfsp.targetConnectedPlayer = connected;
				lfsp.targetPlayerColor = color;
				sendLobbyPack(lfsp);
			}
		}
	}
	else
	{
		gameChat->sendMessageLobby(playerNames.find(myFirstId())->second.name, txt);
	}
}

void CServerHandler::sendGuiAction(ui8 action) const
{
	LobbyGuiAction lga;
	lga.action = static_cast<LobbyGuiAction::EAction>(action);
	sendLobbyPack(lga);
}

void CServerHandler::sendRestartGame() const
{
	if(si->campState && !si->campState->getLoadingBackground().empty())
		ENGINE->windows().createAndPushWindow<CLoadingScreen>(si->campState->getLoadingBackground());
	else
		ENGINE->windows().createAndPushWindow<CLoadingScreen>();
	
	LobbyRestartGame endGame;
	sendLobbyPack(endGame);
}

bool CServerHandler::validateGameStart(bool allowOnlyAI) const
{
	try
	{
		verifyStateBeforeStart(allowOnlyAI ? true : settings["session"]["onlyai"].Bool());
	}
	catch(ModIncompatibility & e)
	{
		logGlobal->warn("Incompatibility exception during start scenario: %s", e.what());

		showServerError(e.getFullErrorMsg());
		return false;
	}
	catch(std::exception & e)
	{
		logGlobal->error("Exception during startScenario: %s", e.what());
		MetaString message;
		message.appendTextID("vcmi.lobby.system.unableStartMap");
		message.appendRawString("\n");
		message.appendTextID("vcmi.lobby.system.reason");
		message.replaceRawString(e.what());
		showServerError(message.toString(&GAME->translator()));
		return false;
	}

	return true;
}

void CServerHandler::sendStartGame(bool allowOnlyAI, bool verify) const
{
	if(verify)
		verifyStateBeforeStart(allowOnlyAI ? true : settings["session"]["onlyai"].Bool());

	// sent first, so that the server prepares the game while loading screen is constructed
	LobbyPrepareStartGame lpsg;
	sendLobbyPack(lpsg);

	LobbyStartGame lsg;
	sendLobbyPack(lsg);

	if(!settings["session"]["headless"].Bool())
	{
		if(si->campState && !si->campState->getLoadingBackground().empty())
			ENGINE->windows().createAndPushWindow<CLoadingScreen>(si->campState->getLoadingBackground());
		else
			ENGINE->windows().createAndPushWindow<CLoadingScreen>();
	}
}

void CServerHandler::startMapAfterConnection(std::shared_ptr<CMapInfo> to)
{
	mapToStart = to;
}

void CServerHandler::installLobbyTexts()
{
	lobbyTextOverlays.clear();

	if(mi && mi->mapHeader)
		lobbyTextOverlays.emplace_back(mi->mapHeader->texts);
	if(si && si->campState)
		lobbyTextOverlays.emplace_back(si->campState->getTexts());
}

void CServerHandler::enableLagCompensation(bool on)
{
	if (on)
		networkLagCompensator = std::make_unique<NetworkLagCompensator>(getNetworkHandler(),  client->gameStatePtr());
	else
		networkLagCompensator.reset();
}

void CServerHandler::setLanPeerReceiveTimeout(std::chrono::minutes timeout)
{
	if(networkConnection && !isServerLocal() && serverMode == EServerMode::LOCAL
		&& loadMode == ELoadMode::MULTI && !hotseatMode)
	{
		// Preview, registration and archive transfers require a payload response.
		// Once registered in the lobby, normal idle heartbeats keep the connection alive.
		networkConnection->setReceiveTimeout(timeout, getState() != EClientState::CONNECTING && !lanArchiveDownloading);
	}
}

void CServerHandler::startGameplay(std::shared_ptr<CGameState> gameState)
{
	if(GAME->mainmenu())
		GAME->mainmenu()->disable();

	// map and campaign texts are inert data - the client is what makes them resolvable.
	// Campaign overlays of earlier scenarios stay installed, so heroes transferred from
	// them keep their names in later scenarios
	gameplayTextOverlays.emplace_back(gameState->getMap().texts);
	if(si->campState)
	{
		gameplayTextOverlays.emplace_back(si->campState->getTexts());
		for(const auto & scenarioTexts : si->campState->getScenarioTexts())
			gameplayTextOverlays.emplace_back(scenarioTexts.second);
	}

	gameplayReplayer = std::make_unique<GameplayReplayer>();

	if (isGuest())
		networkLagCompensator = std::make_unique<NetworkLagCompensator>(getNetworkHandler(), gameState);

	switch(si->mode)
	{
	case EStartMode::NEW_GAME:
		client->newGame(gameState);
		break;
	case EStartMode::CAMPAIGN:
		if(si->campState->conqueredScenarios().empty())
			si->campState->highscoreParameters.clear();
		client->newGame(gameState);
		break;
	case EStartMode::LOAD_GAME:
		client->loadGame(gameState);
		break;
	default:
		throw std::runtime_error("Invalid mode");
	}

	if(ENGINE)
		ENGINE->discord().setPlayingStatus(si, &gameState->getMap(), howManyPlayerInterfaces());

	// After everything initialized we can accept CPackToClient netpacks
	setState(EClientState::GAMEPLAY);

	// The transport owner need not be the current lobby host after a host-role change.
	setLanPeerReceiveTimeout(std::chrono::minutes(3));
}

void CServerHandler::showHighScoresAndEndGameplay(PlayerColor player, bool victory, const StatisticDataSet & statistic)
{
	HighScoreParameter param = HighScore::prepareHighScores(&client->gameState(), player, victory);

	if(victory && client->gameState().getStartInfo()->campState)
	{
		startCampaignScenario(param, client->gameState().getStartInfo()->campState, statistic);
	}
	else
	{
		HighScoreCalculation scenarioHighScores;
		scenarioHighScores.parameters.push_back(param);
		scenarioHighScores.isCampaign = false;

		const bool restoreAfterResults = endGameplay(EGameplayExitMode::DEFER_RESULTS_RESTART);
		GAME->mainmenu()->menu->switchToTab("main");
		if(!ENGINE->isDemoData())
		{
			// Keep victory/defeat and the optional high-score list visible before
			// reloading the restored personal mod resources.
			ENGINE->windows().createAndPushWindow<CHighScoreInputScreen>(victory, scenarioHighScores, statistic,
				restoreAfterResults ? std::function<void()>([]() { restartAfterRestoringLanMods(); }) : std::function<void()>{});
			logNetwork->info("Scenario result screen opened: %s", victory ? "victory" : "defeat");
		}
		else if(restoreAfterResults)
			restartAfterRestoringLanMods();
	}
}

bool CServerHandler::endGameplay(EGameplayExitMode mode)
{
	// a running replay holds the live session hostage - it has to be gone before anything is torn down.
	// Every caller of this method owns the interface mutex, which the replay thread needs to finish.
	if(gameplayReplayer)
	{
		gameplayReplayer->requestStop();

		if(ENGINE)
		{
			auto unlockInterface = vstd::makeUnlockGuard(ENGINE->interfaceMutex);
			gameplayReplayer->waitForFinish();
		}
		else
		{
			gameplayReplayer->waitForFinish();
		}

		gameplayReplayer.reset();
	}

	// nothing renders this map's texts any more, and the next game must not see them
	gameplayTextOverlays.clear();

	client->endNetwork();
	client->finishGameplay();

	// Game is ending
	// Tell the network thread to reach a stable state
	sendClientDisconnecting();
	logNetwork->info("Closed connection.");

	client->endGame();
	client.reset();

	bool restoredPersonalLanMods = false;
	if(loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
	{
		try
		{
			restoredPersonalLanMods = LIBRARY->modh->restoreLanSession();
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after multiplayer game: %s", e.what());
		}
	}

	if (GAME->mainmenu())
	{
		GAME->mainmenu()->enable();
		GAME->mainmenu()->playMusic();
		GAME->mainmenu()->makeActiveInterface();
	}

	if(ENGINE)
		ENGINE->discord().setStatus("", "", {0, 0});

	if(restoredPersonalLanMods)
	{
		if(mode == EGameplayExitMode::NORMAL)
			restartAfterRestoringLanMods();
		else if(mode == EGameplayExitMode::SHOW_RESULTS)
			CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanRestoreRestartRequired"), {});
		// DEFER_RESULTS_RESTART lets the result screens finish before the reload;
		// APPLICATION_EXIT restores the preset but must never reopen VCMI.
	}
	return restoredPersonalLanMods;
}

std::optional<std::string> CServerHandler::canQuickLoadGame(const std::string & path) const
{
	auto mapInfo = std::make_shared<CMapInfo>();
	try
	{
		mapInfo->saveInit(ResourcePath(path, EResType::SAVEGAME));
	}
	catch(const IdentifierResolutionException & e)
	{
		return "Identifier not found.";
	}
	catch(const std::exception & e)
	{
		return "Generic error loading save.";
	}

	// initial start info from quick load slot
	const auto * startInfo1 = mapInfo->scenarioOptionsOfSave.get();
	// initial start info from game state (not current start info)
	const auto * startInfo2 = client->gameState().getInitialStartInfo();

	if (!startInfo1)
		return "Missing quick load start info.";
	if (!startInfo2)
		return "Missing server start info.";
	if (startInfo1->startTime != startInfo2->startTime)
		return "Different initial start time.";
	if (startInfo1->mapname != startInfo2->mapname)
		return "Different map name.";
	if (startInfo1->difficulty != startInfo2->difficulty)
		return "Different difficulty.";
	const auto & playerInfos1 = startInfo1->playerInfos;
	const auto & playerInfos2 = startInfo2->playerInfos;
	if (playerInfos1.size() != playerInfos2.size())
		return "Different number of players.";
	if (!std::equal(playerInfos1.begin(), playerInfos1.end(), playerInfos2.begin(), playerInfos2.end(),
		[](const auto& p1, const auto& p2) { return p1.first == p2.first && p1.second.connectedPlayerIDs == p2.second.connectedPlayerIDs; }))
		return "Different players.";
	return std::nullopt;
}

void CServerHandler::quickLoadGame(const std::string & path)
{
	LobbyQuickLoadGame pack;
	pack.saveFilePath = path;
	sendLobbyPack(pack);
}

void CServerHandler::restartGameplay()
{
	// Before the windows are destroyed, so that they do not send actions for the game being discarded
	setState(EClientState::LOBBY);
	setLanPeerReceiveTimeout(std::chrono::minutes(3));
	client->finishGameplay();
	client->endGame();
	client.reset();

	logicConnection->enterLobbyConnectionMode();
}

void CServerHandler::startCampaignScenario(HighScoreParameter param, std::shared_ptr<CampaignState> cs, const StatisticDataSet & statistic)
{
	std::shared_ptr<CampaignState> ourCampaign = cs;

	if (!cs)
		ourCampaign = si->campState;

	param.campaignName = cs->getNameTranslated(&GAME->translator());
	cs->highscoreParameters.push_back(param);
	auto campaignScoreCalculator = std::make_shared<HighScoreCalculation>();
	campaignScoreCalculator->isCampaign = true;
	campaignScoreCalculator->parameters = cs->highscoreParameters;

	// A completed LAN campaign must finish its epilogue, outro and score screens
	// before reloading the player's restored mod preset. An ongoing campaign
	// keeps its existing lobby transition and manual restart notice.
	const bool finishedCampaign = ourCampaign->isCampaignFinished();
	const bool restoredPersonalLanMods = endGameplay(finishedCampaign
		? EGameplayExitMode::DEFER_RESULTS_RESTART : EGameplayExitMode::SHOW_RESULTS);
	const std::function<void()> afterFinalResults = finishedCampaign && restoredPersonalLanMods
		? std::function<void()>([]() { restartAfterRestoringLanMods(); }) : std::function<void()>{};

	// the game just took its campaign texts down with it, but the epilogue still has to render
	// them - this keeps them up until the transition hands over to the next lobby
	auto campaignTexts = std::make_shared<TranslatorOverlay>(ourCampaign->getTexts());

	auto & epilogue = ourCampaign->scenario(*ourCampaign->lastScenario()).epilog;
	auto finisher = [ourCampaign, campaignScoreCalculator, statistic, campaignTexts, afterFinalResults]()
	{
		if(ourCampaign->campaignSet != "" && ourCampaign->isCampaignFinished())
		{
			Settings entry = persistentStorage.write["completedCampaigns"][ourCampaign->getFilename()];
			entry->Bool() = true;
		}

		if(!ourCampaign->isCampaignFinished())
			GAME->mainmenu()->openCampaignLobby(ourCampaign);
		else
		{
			GAME->mainmenu()->openCampaignScreen(ourCampaign->campaignSet);
			if(!ourCampaign->getOutroVideo().empty() && ENGINE->video().open(ourCampaign->getOutroVideo(), 1))
			{
				ENGINE->music().stopMusic();
				auto rim = ourCampaign->getVideoRim().empty() ? ImagePath::builtin("INTRORIM") : ourCampaign->getVideoRim();
				if(ourCampaign->getVideoRim() == ImagePath::builtin("NONE"))
					rim = ImagePath();
				ENGINE->windows().createAndPushWindow<VideoWindow>(ourCampaign->getOutroVideo(), rim, false, 1, [campaignScoreCalculator, statistic, afterFinalResults](bool skipped){
					ENGINE->windows().createAndPushWindow<CHighScoreInputScreen>(true, *campaignScoreCalculator, statistic, afterFinalResults);
				});
			}
			else
				ENGINE->windows().createAndPushWindow<CHighScoreInputScreen>(true, *campaignScoreCalculator, statistic, afterFinalResults);
		}
	};

	if(epilogue.hasPrologEpilog)
	{
		ENGINE->windows().createAndPushWindow<CPrologEpilogVideo>(epilogue, finisher);
	}
	else
	{
		finisher();
	}
}

void CServerHandler::showServerError(const std::string & txt) const
{
	if(auto w = ENGINE->windows().topWindow<CLoadingScreen>())
		ENGINE->windows().popWindow(w);
	
	CInfoWindow::showInfoDialog(txt, {});
}

int CServerHandler::howManyPlayerInterfaces()
{
	int playerInts = 0;
	for(auto pint : client->playerint)
	{
		if(dynamic_cast<CPlayerInterface *>(pint.second.get()))
			playerInts++;
	}

	return playerInts;
}

ELoadMode CServerHandler::getLoadMode()
{
	if(loadMode != ELoadMode::TUTORIAL && getState() == EClientState::GAMEPLAY)
	{
		if(si->campState)
			return ELoadMode::CAMPAIGN;
		for(auto pn : playerNames)
		{
			if(pn.second.connection != logicConnection->connectionID)
				return ELoadMode::MULTI;
		}
		if(howManyPlayerInterfaces() > 1)  //this condition will work for hotseat mode OR multiplayer with allowed more than 1 color per player to control
			return ELoadMode::MULTI;

		return ELoadMode::SINGLE;
	}
	return loadMode;
}

void CServerHandler::debugStartTest(std::string filename, bool save)
{
	logGlobal->info("Starting debug test with file: %s", filename);
	auto mapInfo = std::make_shared<CMapInfo>();
	if(save)
	{
		resetStateForLobby(EStartMode::LOAD_GAME, ESelectionScreen::loadGame, EServerMode::LOCAL, {});
		mapInfo->saveInit(ResourcePath(filename, EResType::SAVEGAME));
	}
	else
	{
		resetStateForLobby(EStartMode::NEW_GAME, ESelectionScreen::newGame, EServerMode::LOCAL, {});
		mapInfo->mapInit(filename);
	}
	if(settings["session"]["donotstartserver"].Bool())
		connectToServer(getLocalHostname(), getLocalPort());
	else
		startLocalServerAndConnect(false);

	std::this_thread::sleep_for(std::chrono::milliseconds(100));

	while(!settings["session"]["headless"].Bool() && !ENGINE->windows().topWindow<CLobbyScreen>())
		std::this_thread::sleep_for(std::chrono::milliseconds(50));

	while(!mi || mapInfo->fileURI != mi->fileURI)
	{
		setMapInfo(mapInfo);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	// "Click" on color to remove us from it
	setPlayer(myFirstColor());
	while(myFirstColor() != PlayerColor::CANNOT_DETERMINE)
		std::this_thread::sleep_for(std::chrono::milliseconds(50));

	while(true)
	{
		try
		{
			sendStartGame();
			break;
		}
		catch(...)
		{

		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
}

class ServerHandlerCPackVisitor : public ::ICPackVisitor
{
private:
	CServerHandler & handler;

public:
	ServerHandlerCPackVisitor(CServerHandler & handler)
			:handler(handler)
	{
	}

	bool callTyped() override { return false; }

	void visitForLobby(CPackForLobby & lobbyPack) override
	{
		handler.visitForLobby(lobbyPack);
	}

	void visitForClient(CPackForClient & clientPack) override
	{
		handler.visitForClient(clientPack);
	}
};

void CServerHandler::onPacketReceived(const std::shared_ptr<INetworkConnection> & connection, const std::vector<std::byte> & message)
{
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

	if(connection != networkConnection || !logicConnection || getState() == EClientState::DISCONNECTING)
		return;

	auto pack = logicConnection->retrievePack(message);
	ServerHandlerCPackVisitor visitor(*this);
	pack->visit(visitor);
}

void CServerHandler::onDisconnected(const std::shared_ptr<INetworkConnection> & connection, const std::string & errorMessage)
{
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

	if (connection != networkConnection)
	{
		// ServerHandler already closed this connection on its own
		// This is the final call from network thread that informs serverHandler that connection has died
		// ignore it since serverHandler have already shut down this connection (and possibly started a new one)
		return;
	}

	const bool remoteLanGuest = !isServerLocal() && serverMode == EServerMode::LOCAL
		&& loadMode == ELoadMode::MULTI && !hotseatMode;
	const bool pendingRemoteLanJoin = getState() == EClientState::CONNECTING && remoteLanGuest;
	// A preview socket can disconnect before any lobby response arrives.
	// A controlled relaunch must restore personal resources before retrying.
	const bool disconnectedPreview = pendingRemoteLanJoin && lobbyPreviewMode
		&& !lobbyPreviewAutoJoinAfterRelaunch;
	// The preview callback also identifies a legacy join, which has no offer fingerprint.
	const bool rejectedRegistration = pendingRemoteLanJoin && !lobbyPreviewMode && logicConnection
		&& (onLobbyPreviewJoin || logicConnection->uuid.starts_with(LobbyClientConnected::lanJoinUuidPrefix));
	bool mayRefreshJoin = !lanArchiveDownloading && (disconnectedPreview || rejectedRegistration);

	waitForServerShutdown();

	if(getState() == EClientState::DISCONNECTING)
	{
		// Note: this branch can be reached on app shutdown, when main thread holds mutex till destruction
		logNetwork->info("Successfully closed connection to server!");
		return;
	}

	if(lanArchiveDownloading)
	{
		// The socket has already disconnected; cleanup must not send another packet.
		finishLanArchiveDownload(false, false, true);
		return;
	}
	if(lobbyPreviewMode || pendingRemoteLanJoin)
	{
		// A host can reject registration after a successful preview (e.g. the last
		// seat was taken). No lobby exists until LobbyClientConnected arrives.
		if(!lobbyPreviewMode)
			logNetwork->warn("LAN join disconnected before lobby registration: %s", errorMessage);
		lobbyPreviewMode = false;
		lobbyPreviewCapabilityAdvertised = false;
		lobbyPreviewAutoJoinAfterRelaunch = false;
		lobbyPreviewAutoJoinAfterArchives = false;
		lobbyPreviewArchiveConsentIntent = LanArchiveConsentIntent::NONE;
		lobbyPreviewLocalPreparation.reset();
		lobbyPreviewInstalledOnlyApproval = false;
		lobbyPreviewExpectedHostModsSha256.clear();
		onLobbyPreviewJoin = {};
		logicConnection.reset();
		networkConnection.reset();
		setState(EClientState::NONE);
		bool restoredPersonalLanMods = false;
		if(loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
		{
			try
			{
				restoredPersonalLanMods = LIBRARY->modh->restoreLanSession();
				if(restoredPersonalLanMods)
				{
					logNetwork->info("LAN transport disconnected before registration; restored personal mod preset");
					restartAfterRestoringLanMods();
				}
			}
			catch(const std::exception & e)
			{
				mayRefreshJoin = false;
				logNetwork->error("Unable to restore LAN mod preset after pre-lobby disconnection: %s", e.what());
			}
		}
		else
			mayRefreshJoin = false;
		if(ENGINE && ENGINE->windows().topWindow<CSimpleJoinScreen>())
			ENGINE->windows().popWindows(1);
		if(restoredPersonalLanMods)
			return;
		if(mayRefreshJoin && ENGINE && !settings["session"]["headless"].Bool())
		{
			CInfoWindow::showYesNoDialog(
				LIBRARY->generaltexth->translate(disconnectedPreview
					? "vcmi.lobby.preview.lanConnectionRefreshOffer"
					: "vcmi.lobby.preview.lanRegistrationRefreshOffer"), {},
				[this]() { refreshLanLobbyPreview(false); }, []() {});
			logNetwork->info(disconnectedPreview ? "LAN preview disconnect refresh offered"
				: "LAN registration preview refresh offered");
		}
		else
			showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.disconnected"));
		return;
	}

	logNetwork->error("Lost connection to server! Connection has been closed");

	bool disconnectedRemoteLobby = false;
	if(client)
	{
		// The transport has already failed. Do not send LobbyClientDisconnected
		// during endGameplay; finish local teardown and LAN preset restoration.
		auto lostConnection = std::move(networkConnection);
		lostConnection->close();
		const bool restoredPersonalLanMods = endGameplay();
		GAME->mainmenu()->menu->switchToTab("main");
		if(restoredPersonalLanMods)
		{
			// endGameplay already restored the preset and requested its resource reload.
			// Do not open a second dialog or repeat restoration in the old client.
			logNetwork->info("LAN gameplay disconnected; restored personal mod preset");
			return;
		}
		showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.disconnected"));
	}
	else if(remoteLanGuest)
	{
		// The lobby screen needs the old connection ID until its disconnect
		// visitor returns, but no further packets can be sent on this socket.
		auto lostConnection = std::move(networkConnection);
		lostConnection->close();
		mapToStart = nullptr;
		setState(EClientState::NONE);
		if(ENGINE && logicConnection && !settings["session"]["headless"].Bool())
		{
			LobbyClientDisconnected lcd;
			lcd.clientId = logicConnection->connectionID;
			applyPackOnLobbyScreen(lcd);
		}
		logicConnection.reset();
		disconnectedRemoteLobby = true;
	}
	else
	{
		LobbyClientDisconnected lcd;
		lcd.clientId = logicConnection->connectionID;
		applyPackOnLobbyScreen(lcd);
	}

	if(loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
	{
		try
		{
			// Complete the personal-resource reload before opening any disconnect dialog.
			if(LIBRARY->modh->restoreLanSession())
			{
				if(disconnectedRemoteLobby)
					logNetwork->info("LAN lobby disconnected; restored personal mod preset");
				restartAfterRestoringLanMods();
				disconnectedRemoteLobby = false;
			}
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after server disconnection: %s", e.what());
		}
	}

	networkConnection.reset();
	if(disconnectedRemoteLobby && ENGINE && !settings["session"]["headless"].Bool())
		showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.disconnected"));
}

void CServerHandler::waitForServerShutdown()
{
	if (!serverRunner)
		return; // may not exist for guest in MP

	{
		// Release interfaceMutex while waiting for server thread to finish
		// to avoid blocking the GUI thread (same pattern as endNetwork())
		if(ENGINE)
		{
			auto unlockInterface = vstd::makeUnlockGuard(ENGINE->interfaceMutex);
			serverRunner->wait();
		}
		else
		{
			serverRunner->wait();
		}
	}
	int exitCode = serverRunner->exitCode();
	serverRunner.reset();

	if (exitCode == 0)
	{
		logNetwork->info("Server closed correctly");
	}
	else
	{
		if (getState() == EClientState::CONNECTING)
		{
			showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.existingProcess"));
			setState(EClientState::CONNECTION_CANCELLED); // stop attempts to reconnect
		}
		logNetwork->error("Error: server failed to close correctly or crashed!");
		logNetwork->error("Check log file for more info");
	}

	serverRunner.reset();
}

void CServerHandler::visitForLobby(CPackForLobby & lobbyPack)
{
	ApplyOnLobbyHandlerNetPackVisitor visitor(*this);
	lobbyPack.visit(visitor);

	if(visitor.getResult())
	{
		if(!settings["session"]["headless"].Bool())
			applyPackOnLobbyScreen(lobbyPack);
	}
}

void CServerHandler::visitForClient(CPackForClient & clientPack)
{
	if(gameplayReplayer && gameplayReplayer->isActive())
	{
		// a replay has taken the client over, so the live gamestate is not there to receive this pack.
		// Holding the network thread here keeps packs in order and applies them to the live session
		// once the replay is over - the player can end a replay at any time from its overlay
		auto unlockInterface = vstd::makeUnlockGuard(ENGINE->interfaceMutex);
		gameplayReplayer->waitForFinish();
	}

	// not done in CGameState::apply() - lag compensation applies predictions and rollbacks there
	if(client)
		client->gameState().replayLog.recordPack(clientPack, client->gameState());

	if (networkLagCompensator && networkLagCompensator->verifyReply(clientPack))
		return;

	client->handlePack(clientPack);
}

GameplayReplayer & CServerHandler::replayer()
{
	assert(gameplayReplayer);
	return *gameplayReplayer;
}

bool CServerHandler::isReplayActive() const
{
	return gameplayReplayer && gameplayReplayer->isActive();
}

void CServerHandler::sendLobbyPack(const CPackForLobby & pack) const
{
	if(getState() != EClientState::STARTING)
		logicConnection->sendPack(pack);
}

bool CServerHandler::inLobbyRoom() const
{
	return serverMode == EServerMode::LOBBY_HOST || serverMode == EServerMode::LOBBY_GUEST;
}

bool CServerHandler::inGame() const
{
	return logicConnection != nullptr;
}

void CServerHandler::sendGamePack(const CPackForServer & pack) const
{
	if (networkLagCompensator)
		networkLagCompensator->tryPredictReply(pack);

	logicConnection->sendPack(pack);
}

void CServerHandler::startLobbyPreview(const std::string & addr, ui16 port, std::function<void()> onJoin, bool capabilityAdvertised, bool autoJoinAfterRelaunch, std::string approvedHostModsSha256, bool autoJoinAfterArchives, std::optional<LanJoinPreparation> localPreparation, bool installedOnlyApproval, LanArchiveConsentIntent archiveConsentIntent)
{
	lanArchiveApprovedHostOffer.clear(); // A different preview needs fresh content approval.
	pendingLanJoinFingerprint.clear();
	lobbyPreviewExpectedHostModsSha256 = std::move(approvedHostModsSha256);
	lobbyPreviewMode = true;
	lobbyPreviewCapabilityAdvertised = capabilityAdvertised;
	lobbyPreviewAutoJoinAfterRelaunch = autoJoinAfterRelaunch;
	lobbyPreviewAutoJoinAfterArchives = autoJoinAfterArchives;
	lobbyPreviewArchiveConsentIntent = archiveConsentIntent;
	lobbyPreviewLocalPreparation = localPreparation;
	lobbyPreviewInstalledOnlyApproval = installedOnlyApproval;
	onLobbyPreviewJoin = std::move(onJoin);
	connectToServer(addr, port);
}


bool CServerHandler::cancelPendingRemoteJoin()
{
	if(getState() != EClientState::CONNECTING || isServerLocal() || lanArchiveDownloading || serverMode != EServerMode::LOCAL)
		return false;

	// The failure callback completes cancellation before another join can begin.
	setState(EClientState::CONNECTION_CANCELLED);
	if(networkConnection)
		finishCancelledRemoteJoin();
	else
		networkHandler->cancelRemoteConnect(*this);
	return true;
}

void CServerHandler::finishCancelledRemoteJoin()
{
	if(lanArchiveDownloading)
	{
		const bool keepPreview = lanArchiveKeepPreviewOnCancel;
		finishLanArchiveDownload(false, true);
		if(keepPreview)
			return; // Preserve the preview and its Join/Prepare callbacks.
		if(ENGINE && ENGINE->windows().topWindow<GlobalLobbyRoomWindow>())
			ENGINE->windows().popWindows(1);
	}
	lobbyPreviewMode = false;
	lobbyPreviewCapabilityAdvertised = false;
	lobbyPreviewAutoJoinAfterRelaunch = false;
	lobbyPreviewAutoJoinAfterArchives = false;
	lobbyPreviewArchiveConsentIntent = LanArchiveConsentIntent::NONE;
	lobbyPreviewLocalPreparation.reset();
	lobbyPreviewInstalledOnlyApproval = false;
	lobbyPreviewExpectedHostModsSha256.clear();
	pendingLanJoinFingerprint.clear();
	onLobbyPreviewJoin = {};
	const auto oldConnection = std::move(networkConnection);
	logicConnection.reset();
	setState(EClientState::NONE);
	if(oldConnection)
		oldConnection->close();
	logNetwork->info("LAN remote join cancelled before lobby registration");
	if(ENGINE && ENGINE->windows().topWindow<CSimpleJoinScreen>())
		ENGINE->windows().popWindows(1);
	// Close the pending connection before restoring resources or requesting shutdown.
	if(loadMode == ELoadMode::MULTI && !hotseatMode && LIBRARY && LIBRARY->modh)
	{
		try
		{
			if(LIBRARY->modh->restoreLanSession())
				restartAfterRestoringLanMods();
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after cancelling remote join: %s", e.what());
		}
	}
}

bool CServerHandler::beginLanArchiveDownload(const ModCompatibilityInfo & hostMods, const ModArchiveManifest & archives, bool autoJoin)
{
	if(lanArchiveDownloading || getState() != EClientState::NONE || networkConnection
		|| !LIBRARY || !LIBRARY->modh || serverHostname.empty() || serverPort == 0)
		return false;
	const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
	const auto statuses = LIBRARY->modh->verifyLanModList(hostMods);
	const auto available = ModVerificationInfo::inspectHostArchiveAvailability(statuses, archives, userData);
	// Enforce the same complete-offer gate as the preview. Never download a
	// subset of host mods when joining would still be impossible afterwards.
	if(!ModVerificationInfo::canPrepareMissingHostArchives(statuses, available, LIBRARY->modh->getAllMods()))
		return false;
	std::deque<PendingLanArchive> pending;
	std::size_t prepared = 0;
	for(const auto & [rootId, state] : available)
	{
		const auto & offer = archives.at(rootId);
		if(state == LanArchivePreviewState::VERIFIED_IN_CACHE)
		{
			if(!LanModPackageStage::stageVerifiedArchive(userData, rootId, offer.sha256))
				return false;
			++prepared; // Already cached: zero bytes requested from the host.
		}
		else if(state == LanArchivePreviewState::OFFERED_BY_HOST)
			pending.push_back({rootId, offer.sha256, offer.bytes});
	}
	if(pending.empty())
	{
		if(prepared)
		{
			lanArchiveApprovedHostOffer = ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives);
			if(!LanModArchiveCache::rememberApprovedHostOffer(userData, lanArchiveApprovedHostOffer))
				logNetwork->warn("LAN mod approval could not be saved; consent will be requested again");
			showLanArchiveReadyForJoin(lanArchiveApprovedHostOffer, prepared, autoJoin);
		}
		return prepared != 0;
	}
	lanArchivePending = std::move(pending);
	lanArchiveRequestedHostOffer = ModVerificationInfo::fingerprintLanHostOffer(hostMods, archives);
	lanArchiveStaging.clear();
	lanArchiveOffset = 0;
	lanArchiveCachedCount = prepared;
	lanArchiveLastProgressPercent = 101;
	lanArchiveDownloading = true;
	lanArchiveKeepPreviewOnCancel = false;
	lanArchiveAutoJoinAfterDownload = autoJoin;
	reportLanArchiveProgress();
	// Register an archive-only socket; it never consumes a playing seat,
	// starts gameplay or changes installed mods.
	connectToServer(serverHostname, serverPort);
	return true;
}

void CServerHandler::onLanArchiveGuestRegistered()
{
	if(lanArchiveDownloading)
		requestNextLanArchiveChunk();
}

void CServerHandler::reportLanArchiveProgress()
{
	if(!lanArchiveDownloading || lanArchivePending.empty() || !ENGINE)
		return;
	const auto & current = lanArchivePending.front();
	if(current.totalBytes <= 0)
		return;
	const auto percent = static_cast<std::size_t>(
		(static_cast<std::uint64_t>(lanArchiveOffset) * 100) / static_cast<std::uint64_t>(current.totalBytes));
	if(percent == lanArchiveLastProgressPercent)
		return; // Avoid repainting the lobby on every 64 KiB TCP chunk.
	lanArchiveLastProgressPercent = percent;
	for(const auto & room : ENGINE->windows().findWindows<GlobalLobbyRoomWindow>())
		room->showLanArchiveProgress(lanArchiveRequestedHostOffer, lanArchiveCachedCount,
			lanArchiveCachedCount + lanArchivePending.size(), percent);
}

void CServerHandler::requestNextLanArchiveChunk()
{
	if(!lanArchiveDownloading)
		return;
	if(lanArchivePending.empty())
	{
		finishLanArchiveDownload(true);
		return;
	}
	if(!logicConnection || logicConnection->connectionID == GameConnectionID::INVALID)
	{
		finishLanArchiveDownload(false);
		return;
	}
	if(lanArchiveOffset == 0)
	{
		try
		{
			// The OS temp directory can be a size-limited tmpfs or missing (Android).
			const std::filesystem::path incoming = std::filesystem::path(VCMIDirs::get().userCachePath().native()) / "lan-mod-incoming";
			std::filesystem::create_directories(incoming);
			lanArchiveStaging = incoming / ("vcmi-lan-" + LanRelaunchToken::generate() + ".part");
			std::ofstream stage(lanArchiveStaging, std::ios::binary | std::ios::trunc);
			if(!stage)
			{
				finishLanArchiveDownload(false);
				return;
			}
		}
		catch(const std::filesystem::filesystem_error &)
		{
			finishLanArchiveDownload(false);
			return;
		}
	}
	const auto & next = lanArchivePending.front();
	LobbyQueryLanModArchiveChunk query;
	query.rootId = next.rootId;
	query.sha256 = next.sha256;
	query.offset = lanArchiveOffset;
	logicConnection->sendPack(query);
}

void CServerHandler::onLanArchiveChunk(LobbyLanModArchiveChunk & chunk)
{
	if(!lanArchiveDownloading || lanArchivePending.empty())
		return;
	const auto & current = lanArchivePending.front();
	if(!chunk.granted || chunk.rootId != current.rootId
		|| !ModArchiveDigest::sameSha256(chunk.sha256, current.sha256)
		|| chunk.offset != lanArchiveOffset || chunk.totalBytes != current.totalBytes
		|| chunk.data.empty() || chunk.data.size() > 64 * 1024
		|| current.totalBytes <= 0
		|| static_cast<std::uintmax_t>(current.totalBytes) > LanModArchiveCache::maxArchiveBytes
		|| static_cast<std::int64_t>(chunk.data.size()) > current.totalBytes - lanArchiveOffset)
	{
		finishLanArchiveDownload(false);
		return;
	}
	{
		std::ofstream stage(lanArchiveStaging, std::ios::binary | std::ios::app);
		stage.write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
		stage.flush();
		if(!stage)
		{
			finishLanArchiveDownload(false);
			return;
		}
	}
	lanArchiveOffset += static_cast<std::int64_t>(chunk.data.size());
	if(lanArchiveOffset == current.totalBytes)
	{
		const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
		const auto finished = current;
		const auto staging = lanArchiveStaging;
		const auto connection = networkConnection;
		reportLanArchiveProgress();
		bool prepared = false;
		try
		{
			// Packet dispatch holds the GUI mutex. Hashing and extraction must not block drawing or cancellation.
			auto unlockInterface = ENGINE ? vstd::makeUnlockGuard(ENGINE->interfaceMutex) : vstd::unlock_guard<std::mutex>();
			prepared = LanModArchiveCache::publishVerifiedArchive(userData, finished.rootId, finished.sha256, staging)
				&& LanModPackageStage::stageVerifiedArchive(userData, finished.rootId, finished.sha256);
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to verify or unpack LAN mod '%s': %s", finished.rootId, e.what());
		}
		// Cancellation or a new connection may have invalidated the transfer while unlocked.
		if(!lanArchiveDownloading || networkConnection != connection || lanArchiveStaging != staging)
		{
			std::error_code cleanup;
			std::filesystem::remove(staging, cleanup);
			return;
		}
		if(!prepared)
		{
			finishLanArchiveDownload(false);
			return;
		}
		std::error_code cleanup;
		std::filesystem::remove(staging, cleanup);
		lanArchiveStaging.clear();
		lanArchiveOffset = 0;
		lanArchivePending.pop_front();
		++lanArchiveCachedCount;
		lanArchiveLastProgressPercent = 101; // Show 0% at the start of the next archive.
	}
	reportLanArchiveProgress();
	requestNextLanArchiveChunk();
}

void CServerHandler::cancelLanArchiveDownload(bool keepPreview)
{
	if(!lanArchiveDownloading)
		return;
	lanArchiveKeepPreviewOnCancel = keepPreview;
	if(!networkConnection && (getState() == EClientState::CONNECTING || getState() == EClientState::CONNECTION_CANCELLED))
	{
		// Cancel the outstanding TCP attempt before permitting another join.
		setState(EClientState::CONNECTION_CANCELLED);
		networkHandler->cancelRemoteConnect(*this);
		return;
	}
	finishLanArchiveDownload(false, true);
}

void CServerHandler::finishLanArchiveDownload(bool success, bool cancelledByPlayer, bool connectionLost)
{
	if(!lanArchiveDownloading)
		return;
	const auto cachedCount = lanArchiveCachedCount;
	const bool autoJoin = lanArchiveAutoJoinAfterDownload;
	const auto requestedOffer = lanArchiveRequestedHostOffer;
	const bool stoppedInPreview = cancelledByPlayer && lanArchiveKeepPreviewOnCancel;
	lanArchiveKeepPreviewOnCancel = false;
	if(success)
	{
		lanArchiveApprovedHostOffer = lanArchiveRequestedHostOffer;
		const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
		if(!LanModArchiveCache::rememberApprovedHostOffer(userData, lanArchiveApprovedHostOffer))
			logNetwork->warn("LAN mod approval could not be saved; consent will be requested again");
	}
	else
		lanArchiveApprovedHostOffer.clear();
	lanArchiveRequestedHostOffer.clear();
	lanArchiveDownloading = false;
	lanArchiveAutoJoinAfterDownload = false;
	lanArchivePending.clear();
	lanArchiveOffset = 0;
	lanArchiveLastProgressPercent = 101;
	if(!success && ENGINE)
		for(const auto & room : ENGINE->windows().findWindows<GlobalLobbyRoomWindow>())
			room->resetLanArchiveProgress(requestedOffer, stoppedInPreview, autoJoin);
	std::error_code error;
	if(!lanArchiveStaging.empty())
		std::filesystem::remove(lanArchiveStaging, error);
	lanArchiveStaging.clear();
	if(!connectionLost && logicConnection && logicConnection->connectionID != GameConnectionID::INVALID)
	{
		LobbyClientDisconnected leaving;
		leaving.clientId = logicConnection->connectionID;
		logicConnection->sendPack(leaving);
	}
	const auto oldConnection = std::move(networkConnection);
	logicConnection.reset();
	setState(EClientState::NONE);
	if(oldConnection)
		oldConnection->close();
	if(success)
		showLanArchiveReadyForJoin(lanArchiveApprovedHostOffer, cachedCount, autoJoin);
	else if(stoppedInPreview)
		logNetwork->info("LAN archive download stopped in preview; verified packages retained");
	else if(!cancelledByPlayer && ENGINE)
	{
		// The host can withdraw or replace an archive after the original preview.
		// Let the player fetch a fresh offer without approving it or discarding
		// verified archives already downloaded during this attempt.
		if(onLobbyPreviewJoin && ENGINE->windows().topWindow<GlobalLobbyRoomWindow>())
		{
			CInfoWindow::showYesNoDialog(
				LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveRefreshOffer"), {},
				[this, requestedOffer, autoJoin]()
				{
					const auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
					if(!room || !room->matchesLanArchiveOffer(requestedOffer)
						|| !room->allowsLanArchiveConsent() || getState() != EClientState::NONE || networkConnection)
						return;
					const auto address = serverHostname;
					const auto port = serverPort;
					auto join = onLobbyPreviewJoin;
					ENGINE->windows().popWindows(1);
					const bool supportsPreview = ServerDiscovery::probeHostPreview(address, port);
					const auto intent = autoJoin ? LanArchiveConsentIntent::PREPARE_AND_JOIN : LanArchiveConsentIntent::PREPARE_ONLY;
					logNetwork->info("LAN archive retry requesting fresh lobby preview");
					startLobbyPreview(address, port, std::move(join), supportsPreview, false,
						requestedOffer, false, std::nullopt, false, intent);
				}, []() {});
			logNetwork->info("LAN archive preview refresh offered");
		}
		else
			CInfoWindow::showInfoDialog(
				LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadFailed"), {});
	}
}

void CServerHandler::refreshLanLobbyPreview(bool fromRoomPreview)
{
	if(!ENGINE || getState() != EClientState::NONE || networkConnection
		|| (fromRoomPreview && !ENGINE->windows().topWindow<GlobalLobbyRoomWindow>()))
		return;
	const auto address = serverHostname;
	const auto port = serverPort;
	const auto names = localPlayerNames;
	if(fromRoomPreview)
		ENGINE->windows().popWindows(1);
	if(ENGINE->windows().topWindow<CSimpleJoinScreen>())
		ENGINE->windows().popWindows(1);
	logNetwork->info("Refreshing LAN lobby preview");
	// Probe again and never auto-join or approve a changed host offer.
	CMainMenu::openLobby(screenType, false, names, ELoadMode::MULTI,
		battleMode, false, address, port);
}

void CServerHandler::onLobbyPreviewResponse(LobbyModsCheck & pack)
{
	const auto * extendedPreview = dynamic_cast<LobbyModSyncPreview *>(&pack);
	const bool previewCapabilityAdvertised = lobbyPreviewCapabilityAdvertised;
	const bool canPreviewLocalPreparation = previewCapabilityAdvertised && extendedPreview != nullptr;
	const ModArchiveManifest hostArchives = canPreviewLocalPreparation ? extendedPreview->archives : ModArchiveManifest{};
	const bool resumeApprovedJoin = lobbyPreviewAutoJoinAfterRelaunch;
	const bool resumePreparedArchives = lobbyPreviewAutoJoinAfterArchives;
	const auto resumeArchiveConsent = lobbyPreviewArchiveConsentIntent;
	const auto resumeLocalPreparation = lobbyPreviewLocalPreparation;
	const bool installedOnlyApproval = lobbyPreviewInstalledOnlyApproval;
	const std::string approvedHostModsSha256 = std::move(lobbyPreviewExpectedHostModsSha256);
	lobbyPreviewExpectedHostModsSha256.clear();
	lobbyPreviewMode = false;
	lobbyPreviewCapabilityAdvertised = false;
	lobbyPreviewAutoJoinAfterRelaunch = false;
	lobbyPreviewAutoJoinAfterArchives = false;
	lobbyPreviewArchiveConsentIntent = LanArchiveConsentIntent::NONE;
	lobbyPreviewLocalPreparation.reset();
	lobbyPreviewInstalledOnlyApproval = false;

	// Close the temporary query connection
	if(networkConnection)
	{
		networkConnection->close();
		networkConnection.reset();
	}
	logicConnection.reset();
	setState(EClientState::NONE);

	// A missed UDP reply must not downgrade an already approved offer to
	// unbound legacy registration, or unnecessarily roll back a relaunch.
	// Retry negotiation once; an opt-in response still has to match the offer.
	if(!previewCapabilityAdvertised && !approvedHostModsSha256.empty()
		&& (resumeApprovedJoin || resumePreparedArchives || resumeLocalPreparation || resumeArchiveConsent != LanArchiveConsentIntent::NONE)
		&& ServerDiscovery::probeHostPreview(serverHostname, serverPort))
	{
		const auto address = serverHostname;
		const auto port = serverPort;
		auto join = onLobbyPreviewJoin;
		logNetwork->info("LAN approved join renegotiated after legacy preview");
		startLobbyPreview(address, port, std::move(join), true, resumeApprovedJoin,
			approvedHostModsSha256, resumePreparedArchives, resumeLocalPreparation, installedOnlyApproval, resumeArchiveConsent);
		return;
	}

	GlobalLobbyRoom roomDescription;
	roomDescription.gameVersion = pack.vcmiVersion;
	roomDescription.statusID = "open";
	if(canPreviewLocalPreparation)
	{
		using JoinAvailability = LobbyModSyncPreview::JoinAvailability;
		switch(extendedPreview->getJoinAvailability(localPlayerNames.size()))
		{
			case JoinAvailability::OPEN: break;
			case JoinAvailability::FULL: roomDescription.statusID = "full"; break;
			case JoinAvailability::BUSY: roomDescription.statusID = "busy"; break;
			case JoinAvailability::GROUP_TOO_LARGE: roomDescription.statusID = "groupTooLarge"; break;
		}
	}
	roomDescription.playerLimit = canPreviewLocalPreparation ? extendedPreview->humanPlayerSlots : 0;
	roomDescription.modList = pack.mods;
	roomDescription.hostAccountDisplayName = pack.hostAccountDisplayName;

	for(const auto & name : pack.participantNames)
	{
		GlobalLobbyAccount account;
		account.displayName = name;
		roomDescription.participants.push_back(account);
	}

	const ModCompatibilityInfo hostMods = pack.mods;
	const LanRejoinTarget selectedHost{serverHostname, serverPort, canPreviewLocalPreparation,
		localPlayerNames, screenType == ESelectionScreen::loadGame,
		canPreviewLocalPreparation ? ModVerificationInfo::fingerprintLanHostOffer(hostMods, hostArchives) : std::string{}};
	roomDescription.description = selectedHost.displayEndpoint();
	const std::string hostIdentity = pack.hostAccountDisplayName.empty() ? roomDescription.description
		: pack.hostAccountDisplayName + " (" + roomDescription.description + ")";
	const bool samePreparedOffer = resumePreparedArchives && canPreviewLocalPreparation
		&& !approvedHostModsSha256.empty() && selectedHost.approvedHostModsSha256 == approvedHostModsSha256;
	if(canPreviewLocalPreparation)
	{
		const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
		if(samePreparedOffer || LanModArchiveCache::hasApprovedHostOffer(userData, selectedHost.approvedHostModsSha256))
		{
			const auto statuses = LIBRARY->modh->verifyLanModList(hostMods);
			const auto available = ModVerificationInfo::inspectHostArchiveAvailability(statuses, hostArchives, userData);
			if(!available.empty() && std::all_of(available.begin(), available.end(),
				[](const auto & entry){ return entry.second == LanArchivePreviewState::VERIFIED_IN_CACHE; }))
				lanArchiveApprovedHostOffer = selectedHost.approvedHostModsSha256;
		}
	}
	const auto performJoin = [this, hostMods, hostArchives, canPreviewLocalPreparation, selectedHost](LanJoinPreparation preparation, bool reportFailure = true) -> bool
	{
		const auto failPreparation = [reportFailure]()
		{
			if(reportFailure)
				CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanPreparationFailed"), {});
			return false;
		};
		if(!onLobbyPreviewJoin)
			return failPreparation();
		if(canPreviewLocalPreparation)
		{
			const auto statuses = LIBRARY->modh->verifyLanModList(hostMods);
			const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
			// A changed local mod set must not silently switch the approved preparation.
			if(!ModVerificationInfo::matchesLanJoinPreparation(statuses, preparation)
				|| (preparation == LanJoinPreparation::CACHED_ARCHIVES
					&& lanArchiveApprovedHostOffer != selectedHost.approvedHostModsSha256))
			{
				return failPreparation();
			}
			bool relaunchPrepared = false;
			try
			{
				if(plan && plan->requiresChanges())
				{
					auto installedTarget = selectedHost;
					installedTarget.approvedHostModsSha256 = ModVerificationInfo::fingerprintHostMods(hostMods);
					installedTarget.installedOnlyApproval = true;
					relaunchPrepared = LIBRARY->modh->prepareInstalledOnlyLanSession(hostMods, installedTarget);
				}
				else if(!plan)
				{
					// A cached ZIP is not an authorization to execute unknown scripts.
					// "Prepare host mods" asks for explicit trust first.
					if(lanArchiveApprovedHostOffer == selectedHost.approvedHostModsSha256)
						relaunchPrepared = LIBRARY->modh->prepareCachedLanSession(hostMods, hostArchives, selectedHost);
					if(!relaunchPrepared)
					{
						return failPreparation();
					}
				}
			}
			catch(const std::exception & e)
			{
				logNetwork->error("Unable to prepare LAN mods for controlled relaunch: %s", e.what());
				return failPreparation();
			}
			if(relaunchPrepared)
				throw GameShutdownException();
			if(preparation != LanJoinPreparation::DIRECT)
			{
				return failPreparation();
			}
		}
		ENGINE->windows().popWindows(1);
		pendingLanJoinFingerprint = selectedHost.approvedHostModsSha256;
		onLobbyPreviewJoin();
		return true;
	};
	const auto showArchiveConsent = [this, hostMods, hostArchives, hostIdentity](bool autoJoin)
	{
		const auto statuses = LIBRARY->modh->verifyLanModList(hostMods);
		const auto available = ModVerificationInfo::inspectHostArchiveAvailability(statuses, hostArchives,
			std::filesystem::path(VCMIDirs::get().userDataPath().native()));
		const auto bytes = ModVerificationInfo::estimateUncachedArchiveBytes(available, hostArchives);
		std::string question = LIBRARY->generaltexth->translate(autoJoin
			? "vcmi.lobby.preview.lanArchiveConsentJoin" : "vcmi.lobby.preview.lanArchiveConsentPrepareOnly")
			+ "\n" + LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadConsent")
			+ "\n" + hostIdentity + "\n" + std::to_string((bytes + 1023) / 1024) + " KiB";
		// Trust approval must identify the actual host packages, not just their combined size.
		// Include cached archives too: a cache hit alone does not authorize first-time execution.
		for(const auto & description : ModVerificationInfo::describeLanArchiveConsent(hostMods, available, hostArchives))
			question += "\n" + description;
		CInfoWindow::showYesNoDialog(question, {},
			[this, hostMods, hostArchives, autoJoin]()
			{
				if(!beginLanArchiveDownload(hostMods, hostArchives, autoJoin))
					CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadFailed"), {});
			}, []() { logGlobal->info("LAN archive trust declined"); });
		logGlobal->info("LAN archive trust dialog opened: %s", autoJoin ? "prepare-and-join" : "prepare-only");
	};
	ENGINE->windows().createAndPushWindow<GlobalLobbyRoomWindow>(
		roomDescription,
		[this, hostMods, canPreviewLocalPreparation, previewCapabilityAdvertised, selectedHost, performJoin]()
		{
			// A missed UDP reply can leave an upgraded host displayed as a legacy room.
			// Recheck before using unbound legacy registration, but do not loop if an
			// already negotiated host returned a legacy preview.
			if(!previewCapabilityAdvertised && ServerDiscovery::probeHostPreview(serverHostname, serverPort))
			{
				const auto address = serverHostname;
				const auto port = serverPort;
				auto join = onLobbyPreviewJoin;
				ENGINE->windows().popWindows(1);
				logNetwork->info("LAN legacy preview upgraded after fresh capability negotiation");
				startLobbyPreview(address, port, std::move(join), true);
				return;
			}
			if(canPreviewLocalPreparation)
			{
				const auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
				if(!room)
					return;
				const auto preparation = room->allowsInstalledOnlyLanJoin() ? LanJoinPreparation::INSTALLED_ONLY
					: room->allowsPreparedLanJoin() ? LanJoinPreparation::CACHED_ARCHIVES : LanJoinPreparation::DIRECT;
				const auto statuses = LIBRARY->modh->verifyLanModList(hostMods);
				if(!ModVerificationInfo::matchesLanJoinPreparation(statuses, preparation))
				{
					CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanPreparationFailed"), {});
					return;
				}
				if(preparation == LanJoinPreparation::DIRECT || preparation == LanJoinPreparation::INSTALLED_ONLY)
				{
					const auto address = serverHostname;
					const auto port = serverPort;
					auto join = onLobbyPreviewJoin;
					ENGINE->windows().popWindows(1);
					const bool supportsPreview = ServerDiscovery::probeHostPreview(address, port);
					logNetwork->info(preparation == LanJoinPreparation::DIRECT
						? "LAN direct join requesting fresh lobby preview"
						: "LAN installed-only join requesting fresh lobby preview");
					// Local joins do not mount host archives. Bind registration to the
					// fresh full offer, but require the same approved gameplay list.
					startLobbyPreview(address, port, std::move(join), supportsPreview, false,
						ModVerificationInfo::fingerprintHostMods(hostMods), false, preparation);
					return;
				}
				// Reuse the prepared-archive confirmation path for an already
				// trusted cache hit. Do not mount content from a stale preview.
				if(preparation == LanJoinPreparation::CACHED_ARCHIVES)
				{
					if(selectedHost.approvedHostModsSha256.empty()
						|| lanArchiveApprovedHostOffer != selectedHost.approvedHostModsSha256)
					{
						CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanPreparationFailed"), {});
						return;
					}
					const auto address = serverHostname;
					const auto port = serverPort;
					auto join = onLobbyPreviewJoin;
					ENGINE->windows().popWindows(1);
					const bool supportsPreview = ServerDiscovery::probeHostPreview(address, port);
					logNetwork->info("LAN approved cached join requesting fresh lobby preview");
					startLobbyPreview(address, port, std::move(join), supportsPreview, false,
						selectedHost.approvedHostModsSha256, true);
					return;
				}
			}
			performJoin(LanJoinPreparation::DIRECT);
		},
		[this]()
		{
			if(getState() == EClientState::CONNECTION_CANCELLED)
				return;
			cancelLanArchiveDownload();
			// A cancelled post-relaunch preview must not leave the temporary LAN preset active.
			if(LIBRARY && LIBRARY->modh)
			{
				try
				{
					if(LIBRARY->modh->restoreLanSession())
						restartAfterRestoringLanMods();
				}
				catch(const std::exception & e)
				{
					logNetwork->error("Unable to restore LAN mod preset after preview cancellation: %s", e.what());
				}
			}
			if(getState() == EClientState::CONNECTION_CANCELLED)
				return; // The outstanding archive connect will close both windows.
			ENGINE->windows().popWindows(1);
			// Also close the CSimpleJoinScreen that was underneath the preview
			if(auto w = ENGINE->windows().topWindow<CSimpleJoinScreen>())
				ENGINE->windows().popWindows(1);
		},
		canPreviewLocalPreparation, hostArchives,
		[this, selectedHost](bool joinAfterPreparation)
		{
			// Prepare opens a fresh preview before asking the player to trust any archive.
			// A changed offer is displayed for review, never approved automatically.
			const auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
			if(!room || !room->allowsLanArchiveConsent() || selectedHost.approvedHostModsSha256.empty()
				|| getState() != EClientState::NONE || networkConnection)
				return;
			// A prepare-only action never authorizes joining, even if a seat is available.
			const auto consentIntent = joinAfterPreparation && room->allowsLanArchiveJoinAfterPreparation()
				? LanArchiveConsentIntent::PREPARE_AND_JOIN : LanArchiveConsentIntent::PREPARE_ONLY;
			const auto address = serverHostname;
			const auto port = serverPort;
			auto join = onLobbyPreviewJoin;
			ENGINE->windows().popWindows(1);
			const bool supportsPreview = ServerDiscovery::probeHostPreview(address, port);
			logNetwork->info("LAN archive consent requesting fresh lobby preview");
			startLobbyPreview(address, port, std::move(join), supportsPreview, false,
				selectedHost.approvedHostModsSha256, false, std::nullopt, false, consentIntent);
		},
		[this]() { refreshLanLobbyPreview(); });

	if(resumeArchiveConsent != LanArchiveConsentIntent::NONE)
	{
		auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
		if(room && resumeArchiveConsent == LanArchiveConsentIntent::PREPARE_ONLY)
			room->keepLanPrepareOnlyExplicit();
		if(canPreviewLocalPreparation && !approvedHostModsSha256.empty()
			&& selectedHost.approvedHostModsSha256 == approvedHostModsSha256
			&& room && room->allowsLanArchiveConsent()
			&& (resumeArchiveConsent == LanArchiveConsentIntent::PREPARE_ONLY || room->allowsLanArchiveJoinAfterPreparation()))
		{
			std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
			room->deferLanPreviewAction([this, weakRoom, approvedHostModsSha256, showArchiveConsent, resumeArchiveConsent]()
			{
				if(auto openRoom = weakRoom.lock(); openRoom && ENGINE
					&& ENGINE->windows().isTopWindow(openRoom.get())
					&& getState() == EClientState::NONE && !networkConnection
					&& openRoom->matchesLanArchiveOffer(approvedHostModsSha256)
					&& openRoom->allowsLanArchiveConsent()
					&& (resumeArchiveConsent == LanArchiveConsentIntent::PREPARE_ONLY || openRoom->allowsLanArchiveJoinAfterPreparation()))
					showArchiveConsent(resumeArchiveConsent == LanArchiveConsentIntent::PREPARE_AND_JOIN);
			});
		}
		else
		{
			if(room)
				room->showLanPreviewReviewRequired();
			logNetwork->info("LAN archive consent paused by fresh lobby preview");
		}
		return;
	}

	if(resumeLocalPreparation)
	{
		auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
		const auto preparation = *resumeLocalPreparation;
		const auto allowsLocalJoin = [preparation](const GlobalLobbyRoomWindow & preview)
		{
			return preparation == LanJoinPreparation::DIRECT ? preview.allowsDirectLanJoin()
				: preparation == LanJoinPreparation::INSTALLED_ONLY && preview.allowsInstalledOnlyLanJoin();
		};
		// A local join approval follows the gameplay list, not archive publication.
		// Registration still uses the fresh full offer.
		if(canPreviewLocalPreparation && !approvedHostModsSha256.empty()
			&& ModVerificationInfo::fingerprintHostMods(hostMods) == approvedHostModsSha256
			&& room && allowsLocalJoin(*room))
		{
			std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
			room->deferLanPreviewAction([this, weakRoom, performJoin, preparation, allowsLocalJoin]()
			{
				if(auto openRoom = weakRoom.lock(); openRoom && ENGINE
					&& ENGINE->windows().isTopWindow(openRoom.get())
					&& getState() == EClientState::NONE && !networkConnection
					&& allowsLocalJoin(*openRoom))
				{
					logNetwork->info(preparation == LanJoinPreparation::DIRECT
						? "LAN direct join confirmed by fresh lobby preview"
						: "LAN installed-only join confirmed by fresh lobby preview");
					performJoin(preparation);
				}
			});
		}
		else
		{
			if(room)
				room->showLanPreviewReviewRequired();
			logNetwork->info(preparation == LanJoinPreparation::DIRECT
				? "LAN direct auto-join paused by fresh lobby preview"
				: "LAN installed-only auto-join paused by fresh lobby preview");
		}
		return;
	}

	// A completed download is not permission to join a changed or full room.
	// An unchanged offer with all archives still verified can continue without
	// asking the player to approve the same content twice.
	if(resumePreparedArchives)
	{
		auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
		if(samePreparedOffer && lanArchiveApprovedHostOffer == approvedHostModsSha256
			&& room && room->approvePreparedLanJoin(approvedHostModsSha256) && room->allowsPreparedLanJoin())
		{
			logNetwork->info("LAN prepared archives confirmed by fresh lobby preview");
			std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
			room->deferLanPreviewAction([this, weakRoom, approvedHostModsSha256, performJoin]()
			{
				if(auto openRoom = weakRoom.lock(); openRoom && ENGINE
					&& ENGINE->windows().isTopWindow(openRoom.get())
					&& getState() == EClientState::NONE && !networkConnection
					&& openRoom->matchesLanArchiveOffer(approvedHostModsSha256)
					&& openRoom->allowsPreparedLanJoin())
					performJoin(LanJoinPreparation::CACHED_ARCHIVES); // Already rechecked: do not re-enter the preview callback.
			});
		}
		else
		{
			if(room)
				room->showLanPreviewReviewRequired();
			logNetwork->info("LAN prepared archive auto-join paused by fresh lobby preview");
		}
		return;
	}

	// The player approved this LAN room before relaunch. The host may have changed.
	// Continue only if the fresh preview permits joining without further changes.
	if(resumeApprovedJoin)
	{
		if(auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>())
		{
			const bool unchangedHostMods = (!installedOnlyApproval && approvedHostModsSha256.empty())
				|| (canPreviewLocalPreparation && ModVerificationInfo::matchesLanRejoinApproval(
					hostMods, hostArchives, approvedHostModsSha256, installedOnlyApproval));
			const auto rejectJoin = [this, hostMods, canPreviewLocalPreparation, unchangedHostMods, roomStatus = roomDescription.statusID]()
			{
				assert(ENGINE->amIGuiThread());
				logNetwork->info("LAN automatic rejoin rejection on GUI thread");
				if(unchangedHostMods && canPreviewLocalPreparation && roomStatus != "open")
					logNetwork->info("LAN automatic rejoin rejected: room status %s", roomStatus);
				// An installed mod can have the correct version but different loaded
				// gameplay settings. Report this separately from a changed host offer.
				if(unchangedHostMods && canPreviewLocalPreparation)
				{
					for(const auto & [modId, status] : LIBRARY->modh->verifyLanModList(hostMods))
					{
						if(status != ModVerificationStatus::VERSION_MISMATCH)
							continue;
						const auto local = LIBRARY->modh->getLanModVerificationInfo(modId);
						const auto & remote = hostMods.at(modId);
						if(local.version == remote.version && remote.checksum != 0 && local.checksum != remote.checksum)
							logNetwork->warn("LAN rejoin rejected: gameplay content differs for mod %s", modId);
					}
				}
				// Do not leave the temporary LAN preset active after a rejected rejoin.
				try
				{
					if(LIBRARY->modh->restoreLanSession())
						restartAfterRestoringLanMods();
				}
				catch(const std::exception & e)
				{
					logNetwork->error("Unable to restore LAN mod preset after rejected automatic rejoin: %s", e.what());
				}
				ENGINE->windows().popWindows(1);
				if(ENGINE->windows().topWindow<CSimpleJoinScreen>())
					ENGINE->windows().popWindows(1);
				onLobbyPreviewJoin = {};
				CInfoWindow::showInfoDialog(
					LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanRejoinRejected"), {});
			};
			// Keep the one-shot rejoin with its preview if another window temporarily covers it.
			// Cancellation clears the pending action; registration remains bound to the approved offer.
			std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
			room->lockLanAutomaticRejoin([this, weakRoom, performJoin, rejectJoin, canPreviewLocalPreparation, unchangedHostMods]()
			{
				auto openRoom = weakRoom.lock();
				if(!openRoom || !ENGINE || !ENGINE->windows().isTopWindow(openRoom.get())
					|| getState() != EClientState::NONE || networkConnection)
					return;
				assert(ENGINE->amIGuiThread());
				if(!unchangedHostMods || !openRoom->allowsDirectLanJoin())
				{
					rejectJoin();
					return;
				}
				if(ENGINE->amIGuiThread())
					logNetwork->info("LAN automatic rejoin confirmed on GUI thread");
				const bool joinStarted = openRoom->allowsDirectLanJoin() && (canPreviewLocalPreparation
					? performJoin(LanJoinPreparation::DIRECT, false)
					: openRoom->joinIfCompatible());
				if(!joinStarted)
					rejectJoin();
			});
		}
	}
}
