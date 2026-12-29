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
#include "ClientLibraries.h"
#include "../lib/modding/LanModSession.h"
#include "GameInstance.h"
#include "LobbyClientNetPackVisitors.h"
#include "ServerRunner.h"
#include "Discord.h"

#include "globalLobby/GlobalLobbyClient.h"
#include "globalLobby/GlobalLobbyRoomWindow.h"
#include "globalLobby/GlobalLobbyWindow.h"

#include "gui/WindowHandler.h"

#include "lobby/CSelectionBase.h"
#include "lobby/CLobbyScreen.h"
#include "lobby/CBonusSelection.h"

#include "adventureMap/AdventureMapInterface.h"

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
#include "../lib/ScopeGuard.h"

#include <fstream>
#include "../lib/modding/ModSnapshot.h"
#include "../lib/modding/ModManager.h"
#include "../lib/rmg/CMapGenOptions.h"
#include "../lib/serializer/GameConnection.h"
#include "../lib/UnlockGuard.h"

#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/uuid/uuid_generators.hpp>

#include <vcmi/events/EventBus.h>

// The LAN preset is already restored on disk. Exit the old asset-loading process
// through the GUI loop, then launch the normal client with no rejoin token.
static void restartAfterRestoringLanMods()
{
	if(!ENGINE || !LIBRARY)
		return;
#if defined(VCMI_LAN_RELAUNCH_SUPPORTED)
	GAME->libraries().lanSession().requestLanRestoreRelaunch();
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
static void showLanArchiveReadyForJoin(const std::string & fingerprint, std::size_t preparedCount)
{
	if(!ENGINE)
		return;

	std::string message = LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadDone")
		+ " (" + std::to_string(preparedCount) + ")";
	for(const auto & room : ENGINE->windows().findWindows<GlobalLobbyRoomWindow>())
	{
		if(!room->approvePreparedLanJoin(fingerprint))
			continue;

		// First-use trust was already confirmed before staging. Continue
		// automatically without a second confirmation, while still allowing
		// the player to close the room before the next frame.
		std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
		ENGINE->dispatchMainThread([weakRoom, fingerprint]()
		{
			if(auto openRoom = weakRoom.lock())
				openRoom->joinApprovedLanSession(fingerprint);
		});
		return;
	}

	CInfoWindow::showInfoDialog(message, {});
}

CServerHandler::~CServerHandler()
{
	libraryReloadWait.requestTermination();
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
	// network thread may wait for a library reload that will never finish, since main loop is over
	libraryReloadWait.requestTermination();
	waitForNetworkThread();
}

CServerHandler::CServerHandler()
	: networkHandler(INetworkHandler::createHandler())
	, lobbyClient(std::make_unique<GlobalLobbyClient>())
	, gameChat(std::make_unique<GameChatHandler>())
	, threadNetwork(&CServerHandler::threadRunNetwork, this)
	, state(EClientState::NONE)
	, serverPort(0)
	, screenType(ESelectionScreen::unknown)
	, serverMode(EServerMode::NONE)
	, loadMode(ELoadMode::NONE)
	, hotseatMode(false)
	, battleMode(false)
	, client(nullptr)
{
	uuid = boost::uuids::to_string(boost::uuids::random_generator()());
}

void CServerHandler::onLibraryUnloading()
{
	assert(!client);
	lobbyTextOverlays.clear();
	si = std::make_shared<StartInfo>();
	mi.reset();
	if(lobbyClient)
		lobbyClient->releaseLobbyWindow();
}

void CServerHandler::reloadLibrary(const LobbyReloadMods & pack)
{
	const ModSnapshot snapshot = GAME->libraries().mods().createSnapshot(pack.mods, pack.exact);
	fileToSelectAfterReload = pack.selectedFile;
	libraryReloadWait.setBusy();

	const auto onFinished = [this](bool success)
	{
		if(serverRunner)
			serverRunner->onLibraryReloaded(success);

		// reload has closed all windows
		showMainMenu();

		if(success || (serverRunner && serverRunner->sharesLibrary()))
		{
			// new lobby screen loads its list on the first state, as for a client that has just connected
			hostClientId = GameConnectionID::INVALID;
			openLobbyScreen();
		}
		else
			sendClientDisconnecting(); // server has its new library, so the lobby can not continue with the previous one
		libraryReloadWait.setFree();
	};

	if(!ENGINE)
	{
		GAME->libraries().reloadLibrary(snapshot, onFinished);
		return;
	}

	ENGINE->dispatchMainThread([snapshot, onFinished]()
	{
		GAME->libraries().reloadLibrary(snapshot, onFinished);
	});

	auto unlockInterface = vstd::makeUnlockGuard(ENGINE->interfaceMutex);
	libraryReloadWait.waitWhileBusy();
}

void CServerHandler::openLobbyScreen()
{
	if(!ENGINE || settings["session"]["headless"].Bool())
		return;

	// if global lobby is open, pop all dialogs on top of it as well as lobby itself
	while(!ENGINE->windows().findWindows<GlobalLobbyWindow>().empty())
		ENGINE->windows().popWindows(1);

	ENGINE->windows().createAndPushWindow<CLobbyScreen>(screenType, campaignToStart.has_value());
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
	setState(EClientState::NONE);
	serverMode = newServerMode;
	loadMode = ELoadMode::NONE;
	scenarioToStart.reset();
	campaignToStart.reset();
	// si is replaced below - texts of the previous lobby must not shadow those of the next one
	lobbyTextOverlays.clear();
	hotseatMode = false;
	battleMode = false;
	lobbyPreviewMode = false;
	th = std::make_unique<CStopWatch>();
	closeConnection();
	si = std::make_shared<StartInfo>();
	mi.reset();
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
	serverRunner->start(loadMode == ELoadMode::MULTI && !hotseatMode, connectToLobby, si);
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

		networkHandler->connectToRemote(*this, addr, port);
	}
	else
	{
		serverRunner->connect(*networkHandler, *this);
	}
}

void CServerHandler::onConnectionFailed(const std::string & errorMessage)
{
	assert(getState() == EClientState::CONNECTING);
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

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
		if(lobbyPreviewMode)
		{
			// A failed TCP preview must not leave a blocked Join screen behind.
			lobbyPreviewMode = false;
			lobbyPreviewCapabilityAdvertised = false;
			lobbyPreviewAutoJoinAfterRelaunch = false;
			onLobbyPreviewJoin = {};
			if(ENGINE && ENGINE->windows().topWindow<CSimpleJoinScreen>())
				ENGINE->windows().popWindows(1);
		}
		if(loadMode == ELoadMode::MULTI && !hotseatMode)
		{
			try
			{
				if(GAME->libraries().lanSession().restoreLanSession())
					restartAfterRestoringLanMods();
			}
			catch(const std::exception & e)
			{
				logNetwork->error("Unable to restore LAN mod preset after failed server connection: %s", e.what());
			}
		}

		if(settings["session"]["headless"].Bool())
		{
			// headless client has no windows and only waits for the network thread, so ending the thread exits the client
			logNetwork->error("Cannot connect to server: %s", errorMessage);
			stopNetwork();
			return;
		}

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
		if(loadMode == ELoadMode::MULTI && !hotseatMode)
		{
			try
			{
				if(GAME->libraries().lanSession().restoreLanSession())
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

	if(getState() == EClientState::CONNECTION_CANCELLED)
	{
		logNetwork->info("Connection aborted by player!");
		netConnection->close();
		waitForServerShutdown();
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
	logicConnection->uuid = lanArchiveDownloading ? "vcmi-lan-archive:" + uuid : uuid;
	logicConnection->enterLobbyConnectionMode();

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
	scenarioToStart.reset();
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
	logicConnection.reset();
	waitForServerShutdown();
	GAME->libraries().requestReturnToHomeLibrary();

	// Leaving the lobby does not call endGameplay(), so restore its LAN preset here.
	// In gameplay, endGameplay() restores only after the client has released its resources.
	if(!client && loadMode == ELoadMode::MULTI && !hotseatMode)
	{
		try
		{
			if(GAME->libraries().lanSession().restoreLanSession())
				restartAfterRestoringLanMods();
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after leaving multiplayer lobby: %s", e.what());
		}
	}
}

void CServerHandler::startCampaign(const std::string & fileURI, const std::string & campaignSet) const
{
	LobbySetCampaign lsc;
	lsc.fileURI = fileURI;
	lsc.campaignSet = campaignSet;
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

void CServerHandler::selectScenario(const ScenarioSelection & selection, std::shared_ptr<CMapGenOptions> mapGenOpts, bool reloadMods) const
{
	LobbySetMap lsm;
	lsm.selection = selection;
	lsm.mapGenOpts = mapGenOpts;
	lsm.reloadMods = reloadMods;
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
	if(command == "!forcep")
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
	if(si->campState && !si->campState->getCampaign().getLoadingBackground().empty())
		ENGINE->windows().createAndPushWindow<CLoadingScreen>(si->campState->getCampaign().getLoadingBackground());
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
		if(si->campState && !si->campState->getCampaign().getLoadingBackground().empty())
			ENGINE->windows().createAndPushWindow<CLoadingScreen>(si->campState->getCampaign().getLoadingBackground());
		else
			ENGINE->windows().createAndPushWindow<CLoadingScreen>();
	}
}

std::string CServerHandler::takeFileToSelectAfterReload()
{
	return std::exchange(fileToSelectAfterReload, {});
}

void CServerHandler::startScenarioAfterConnection(const ScenarioSelection & selection, bool reloadMods)
{
	scenarioToStart = selection;
	reloadModsForScenarioToStart = reloadMods;
}

void CServerHandler::installLobbyTexts()
{
	lobbyTextOverlays.clear();

	if(mi && mi->mapHeader)
		lobbyTextOverlays.emplace_back(mi->mapHeader->texts);
	if(mi && mi->campaign)
		lobbyTextOverlays.emplace_back(mi->campaign->getTexts());
	if(si && si->campState)
		lobbyTextOverlays.emplace_back(si->campState->getCampaign().getTexts());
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
		gameplayTextOverlays.emplace_back(si->campState->getCampaign().getTexts());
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

	// lobby packs are not sent while starting
	quickSaveAvailable = false;
	if(isHost())
	{
		LobbyRequestQuickLoadInfo request;
		sendLobbyPack(request);
	}
}

void CServerHandler::showHighScoresAndEndGameplay(PlayerColor player, bool victory, const StatisticDataSet & statistic)
{
	if(victory && client->gameState().getStartInfo()->campState)
	{
		startCampaignScenario(client->gameState().getStartInfo()->campState, statistic);
	}
	else
	{
		HighScoreCalculation scenarioHighScores;
		scenarioHighScores.parameters.push_back(HighScore::prepareHighScores(&client->gameState(), player, victory));
		scenarioHighScores.isCampaign = false;

		const bool restoreAfterResults = endGameplay(EGameplayExitMode::DEFER_RESULTS_RESTART);
		GAME->mainmenu()->menu->switchToTab("main");
		if(!ENGINE->isDemoData())
		{
			// Keep victory/defeat and the optional high-score list visible before
			// reloading the restored personal mod resources.
			ENGINE->windows().createAndPushWindow<CHighScoreInputScreen>(victory, scenarioHighScores, statistic,
				restoreAfterResults ? std::function<void()>([]() { restartAfterRestoringLanMods(); }) : std::function<void()>{});
		}
		else if(restoreAfterResults)
			restartAfterRestoringLanMods();
	}
}

void CServerHandler::stopGameplay()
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
}

void CServerHandler::destroyGameplay()
{
	client->endGame();
	client.reset();
}

void CServerHandler::showMainMenu()
{
	if (GAME->mainmenu())
	{
		GAME->mainmenu()->enable();
		GAME->mainmenu()->playMusic();
		GAME->mainmenu()->makeActiveInterface();
	}

	if(ENGINE)
		ENGINE->discord().setStatus("", "", {0, 0});
}

bool CServerHandler::endGameplay(EGameplayExitMode mode)
{
	stopGameplay();

	// Game is ending
	// Tell the network thread to reach a stable state
	sendClientDisconnecting();
	logNetwork->info("Closed connection.");

	destroyGameplay();

	bool restoredPersonalLanMods = false;
	if(loadMode == ELoadMode::MULTI && !hotseatMode)
	{
		try
		{
			restoredPersonalLanMods = GAME->libraries().lanSession().restoreLanSession();
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after multiplayer game: %s", e.what());
		}
	}

	showMainMenu();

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

void CServerHandler::endCampaignScenario()
{
	// the connection stays open for the lobby of the next scenario
	setState(EClientState::CAMPAIGN_SCENARIO_WON);
	stopGameplay();
	destroyGameplay();
	showMainMenu();
}

bool CServerHandler::hasQuickSave() const
{
	return quickSaveAvailable;
}

void CServerHandler::onQuickSaveWritten()
{
	quickSaveAvailable = true;
	if(adventureInt)
		adventureInt->updateActiveState();
}

void CServerHandler::quickLoadGame() const
{
	LobbyQuickLoadGame pack;
	sendLobbyPack(pack);
}

void CServerHandler::restartGameplay()
{
	// Before the windows are destroyed, so that they do not send actions for the game being discarded
	setState(EClientState::LOBBY);
	stopGameplay();
	destroyGameplay();

	logicConnection->enterLobbyConnectionMode();
}

void CServerHandler::sendNextCampaignScenario() const
{
	LobbyNextCampaignScenario pack;
	sendLobbyPack(pack);
}

void CServerHandler::openNextCampaignScenarioLobby()
{
	logicConnection->enterLobbyConnectionMode();

	// the lobby of the next scenario is set up as for a client that has just connected
	hostClientId = GameConnectionID::INVALID;
	si = std::make_shared<StartInfo>();
	mi.reset();
	lobbyTextOverlays.clear();
	setState(EClientState::LOBBY);

	if(!settings["session"]["headless"].Bool())
		ENGINE->windows().createAndPushWindow<CLobbyScreen>(ESelectionScreen::campaignList, true);
}

void CServerHandler::startCampaignScenario(std::shared_ptr<CampaignState> ourCampaign, const StatisticDataSet & statistic)
{
	auto campaignScoreCalculator = std::make_shared<HighScoreCalculation>();
	campaignScoreCalculator->isCampaign = true;
	campaignScoreCalculator->parameters = ourCampaign->highscoreParameters;
	for(auto & param : campaignScoreCalculator->parameters)
		param.campaignName = ourCampaign->getCampaign().getNameTranslated(&GAME->translator());

	const bool finishedCampaign = ourCampaign->isCampaignFinished();
	bool restoredPersonalLanMods = false;
	if(finishedCampaign)
	{
		// A completed LAN campaign must finish its epilogue, outro and score screens
		// before reloading the player's restored mod preset.
		restoredPersonalLanMods = endGameplay(EGameplayExitMode::DEFER_RESULTS_RESTART);
	}
	else
		endCampaignScenario();
	const std::function<void()> afterFinalResults = restoredPersonalLanMods
		? std::function<void()>([]() { restartAfterRestoringLanMods(); }) : std::function<void()>{};

	// the game just took its campaign texts down with it, but the epilogue still has to render
	// them - this keeps them up until the transition hands over to the next lobby
	auto campaignTexts = std::make_shared<TranslatorOverlay>(ourCampaign->getCampaign().getTexts());

	auto & epilogue = ourCampaign->getCampaign().scenario(*ourCampaign->lastScenario()).epilog;
	auto finisher = [ourCampaign, campaignScoreCalculator, statistic, campaignTexts, afterFinalResults]()
	{
		if(ourCampaign->campaignSet != "" && ourCampaign->isCampaignFinished())
		{
			Settings entry = persistentStorage.write["completedCampaigns"][ourCampaign->getCampaign().getFilename()];
			entry->Bool() = true;
		}

		if(!ourCampaign->isCampaignFinished())
		{
			// otherwise connection was lost during the epilogue, and the error is already shown
			if(GAME->server().getState() == EClientState::CAMPAIGN_SCENARIO_WON)
				GAME->server().sendNextCampaignScenario();
		}
		else
		{
			GAME->mainmenu()->openCampaignScreen(ourCampaign->campaignSet);
			if(!ourCampaign->getCampaign().getOutroVideo().empty() && ENGINE->video().open(ourCampaign->getCampaign().getOutroVideo(), 1))
			{
				ENGINE->music().stopMusic();
				auto rim = ourCampaign->getCampaign().getVideoRim().empty() ? ImagePath::builtin("INTRORIM") : ourCampaign->getCampaign().getVideoRim();
				if(ourCampaign->getCampaign().getVideoRim() == ImagePath::builtin("NONE"))
					rim = ImagePath();
				ENGINE->windows().createAndPushWindow<VideoWindow>(ourCampaign->getCampaign().getOutroVideo(), rim, false, 1, [campaignScoreCalculator, statistic, afterFinalResults](bool skipped){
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
	ScenarioSelection selection;
	selection.fileURI = filename;
	if(save)
	{
		resetStateForLobby(EStartMode::LOAD_GAME, ESelectionScreen::loadGame, EServerMode::LOCAL, {});
		selection.type = ScenarioSelection::EType::SAVE;
	}
	else
	{
		resetStateForLobby(EStartMode::NEW_GAME, ESelectionScreen::newGame, EServerMode::LOCAL, {});
		selection.type = ScenarioSelection::EType::MAP;
	}
	startScenarioAfterConnection(selection, true);

	if(settings["session"]["donotstartserver"].Bool())
		connectToServer(getLocalHostname(), getLocalPort());
	else
		startLocalServerAndConnect(false);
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

void CServerHandler::onPacketReceived(const std::shared_ptr<INetworkConnection> &, const std::vector<std::byte> & message)
{
	std::unique_lock<std::mutex> interfaceLock;
	if(ENGINE)
		interfaceLock = std::unique_lock<std::mutex>(ENGINE->interfaceMutex);

	if(getState() == EClientState::DISCONNECTING)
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
	if(lobbyPreviewMode)
	{
		// The query connection has no game lobby screen. An unexpected disconnect
		// must not dispatch LobbyClientDisconnected to a nonexistent lobby.
		// Restore a temporary mod preset if a post-relaunch preview has failed.
		lobbyPreviewMode = false;
		lobbyPreviewCapabilityAdvertised = false;
		lobbyPreviewAutoJoinAfterRelaunch = false;
		onLobbyPreviewJoin = {};
		logicConnection.reset();
		networkConnection.reset();
		setState(EClientState::NONE);
		if(loadMode == ELoadMode::MULTI && !hotseatMode)
		{
			try
			{
				if(GAME->libraries().lanSession().restoreLanSession())
					restartAfterRestoringLanMods();
			}
			catch(const std::exception & e)
			{
				logNetwork->error("Unable to restore LAN mod preset after preview disconnection: %s", e.what());
			}
		}
		if(ENGINE && ENGINE->windows().topWindow<CSimpleJoinScreen>())
			ENGINE->windows().popWindows(1);
		showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.disconnected"));
		return;
	}

	logNetwork->error("Lost connection to server! Connection has been closed");
	GAME->libraries().requestReturnToHomeLibrary();

	if(getState() == EClientState::CAMPAIGN_SCENARIO_WON)
	{
		// main menu is already shown under the epilogue
		setState(EClientState::NONE);
		showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.disconnected"));
	}
	else if(client)
	{
		endGameplay();
		GAME->mainmenu()->menu->switchToTab("main");
		showServerError(LIBRARY->generaltexth->translate("vcmi.server.errors.disconnected"));
	}
	else
	{
		LobbyClientDisconnected lcd;
		lcd.clientId = logicConnection->connectionID;
		applyPackOnLobbyScreen(lcd);
	}

	if(loadMode == ELoadMode::MULTI && !hotseatMode)
	{
		try
		{
			// A lobby disconnect can restore the preset on disk while the loaded resources
			// still belong to the LAN host. Make the required reload visible to the player.
			if(GAME->libraries().lanSession().restoreLanSession())
				restartAfterRestoringLanMods();
		}
		catch(const std::exception & e)
		{
			logNetwork->error("Unable to restore LAN mod preset after server disconnection: %s", e.what());
		}
	}

	networkConnection.reset();
}

void CServerHandler::closeConnection()
{
	if(networkConnection)
	{
		networkConnection->close();
		networkConnection.reset();
	}
	logicConnection.reset();
}

void CServerHandler::cancelConnection()
{
	setState(EClientState::CONNECTION_CANCELLED);
	lobbyPreviewMode = false;

	const bool established = networkConnection != nullptr;
	closeConnection();

	// server of a pending local connection is shut down in onTimer or onConnectionEstablished instead
	if(established)
		waitForServerShutdown();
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
	// the server still announces the end of the game to other players of a won campaign scenario
	if(getState() == EClientState::CAMPAIGN_SCENARIO_WON)
		return;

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

void CServerHandler::startLobbyPreview(const std::string & addr, ui16 port, std::function<void()> onJoin, bool capabilityAdvertised, bool autoJoinAfterRelaunch, std::string approvedHostModsSha256)
{
	lanArchiveApprovedHostOffer.clear(); // A different preview needs fresh content approval.
	lobbyPreviewExpectedHostModsSha256 = std::move(approvedHostModsSha256);
	lobbyPreviewMode = true;
	lobbyPreviewCapabilityAdvertised = capabilityAdvertised;
	lobbyPreviewAutoJoinAfterRelaunch = autoJoinAfterRelaunch;
	onLobbyPreviewJoin = std::move(onJoin);
	connectToServer(addr, port);
}


bool CServerHandler::beginLanArchiveDownload(const ModCompatibilityInfo & hostMods, const ModArchiveManifest & archives)
{
	if(lanArchiveDownloading || getState() != EClientState::NONE || networkConnection
		|| !LIBRARY || serverHostname.empty() || serverPort == 0)
		return false;
	const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
	const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(hostMods);
	const auto available = ModVerificationInfo::inspectHostArchiveAvailability(statuses, archives, userData);
	// Enforce the same complete-offer gate as the preview. Never download a
	// subset of host mods when joining would still be impossible afterwards.
	if(!ModVerificationInfo::canPrepareMissingHostArchives(statuses, available, LIBRARY->modh->getInstalledMods()))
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
			showLanArchiveReadyForJoin(lanArchiveApprovedHostOffer, prepared);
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
	reportLanArchiveProgress();
	// The existing server requires a registered lobby guest for archive chunks.
	// This temporary connection never starts gameplay or changes installed mods.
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
		logNetwork->warn("LAN mod '%s': host did not send the expected archive chunk at offset %d (granted: %d)",
			current.rootId, lanArchiveOffset, chunk.granted);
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
		const auto started = std::chrono::steady_clock::now();
		logNetwork->info("LAN mod '%s': downloaded %d bytes, verifying and unpacking", finished.rootId, finished.totalBytes);
		if(ENGINE)
			for(const auto & room : ENGINE->windows().findWindows<GlobalLobbyRoomWindow>())
				room->showLanArchiveProgress(lanArchiveRequestedHostOffer, lanArchiveCachedCount,
					lanArchiveCachedCount + lanArchivePending.size(), 100);
		bool prepared = false;
		{
			// Hashing and unpacking a large mod takes minutes on a phone. onPacketReceived holds the interface
			// mutex; release it meanwhile so that the GUI keeps drawing and the player can cancel.
			const bool unlocked = ENGINE != nullptr;
			if(unlocked)
				ENGINE->interfaceMutex.unlock();
			const auto relock = vstd::makeScopeGuard([unlocked](){ if(unlocked) ENGINE->interfaceMutex.lock(); });
			prepared = LanModArchiveCache::publishVerifiedArchive(userData, finished.rootId, finished.sha256, staging)
				&& LanModPackageStage::stageVerifiedArchive(userData, finished.rootId, finished.sha256);
		}
		// The player may have cancelled the download while the interface was unlocked.
		if(!lanArchiveDownloading || lanArchivePending.empty() || lanArchivePending.front().rootId != finished.rootId)
			return;
		if(!prepared)
		{
			finishLanArchiveDownload(false);
			return;
		}
		logNetwork->info("LAN mod '%s': cached and unpacked in %d ms", finished.rootId,
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
		std::error_code cleanup;
		std::filesystem::remove(lanArchiveStaging, cleanup);
		lanArchiveStaging.clear();
		lanArchiveOffset = 0;
		lanArchivePending.pop_front();
		++lanArchiveCachedCount;
		lanArchiveLastProgressPercent = 101; // Show 0% at the start of the next archive.
	}
	reportLanArchiveProgress();
	requestNextLanArchiveChunk();
}

void CServerHandler::cancelLanArchiveDownload()
{
	if(lanArchiveDownloading)
		finishLanArchiveDownload(false, true);
}

void CServerHandler::finishLanArchiveDownload(bool success, bool cancelledByPlayer, bool connectionLost)
{
	if(!lanArchiveDownloading)
		return;
	logNetwork->info("LAN mod download finished: success %d, cancelled %d, connection lost %d, archives cached %d",
		success, cancelledByPlayer, connectionLost, lanArchiveCachedCount);
	const auto cachedCount = lanArchiveCachedCount;
	const auto requestedOffer = lanArchiveRequestedHostOffer;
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
	lanArchivePending.clear();
	lanArchiveOffset = 0;
	lanArchiveLastProgressPercent = 101;
	if(!success && ENGINE)
		for(const auto & room : ENGINE->windows().findWindows<GlobalLobbyRoomWindow>())
			room->resetLanArchiveProgress(requestedOffer);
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
		showLanArchiveReadyForJoin(lanArchiveApprovedHostOffer, cachedCount);
	else if(!cancelledByPlayer && ENGINE)
		CInfoWindow::showInfoDialog(
			LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadFailed"), {});
}

void CServerHandler::onLobbyPreviewResponse(LobbyModsCheck & pack)
{
	const auto * extendedPreview = dynamic_cast<LobbyModSyncPreview *>(&pack);
	const bool canPreviewLocalPreparation = lobbyPreviewCapabilityAdvertised && extendedPreview != nullptr;
	const ModArchiveManifest hostArchives = canPreviewLocalPreparation ? extendedPreview->archives : ModArchiveManifest{};
	const bool resumeApprovedJoin = lobbyPreviewAutoJoinAfterRelaunch;
	const std::string approvedHostModsSha256 = std::move(lobbyPreviewExpectedHostModsSha256);
	lobbyPreviewExpectedHostModsSha256.clear();
	lobbyPreviewMode = false;
	lobbyPreviewCapabilityAdvertised = false;
	lobbyPreviewAutoJoinAfterRelaunch = false;

	// Close the temporary query connection
	if(networkConnection)
	{
		networkConnection->close();
		networkConnection.reset();
	}
	logicConnection.reset();
	setState(EClientState::NONE);

	GlobalLobbyRoom roomDescription;
	roomDescription.gameVersion = pack.vcmiVersion;
	roomDescription.statusID = canPreviewLocalPreparation && !extendedPreview->acceptingPlayers ? "busy" : "open";
	roomDescription.playerLimit = canPreviewLocalPreparation ? extendedPreview->humanPlayerSlots : 0;
	roomDescription.modList = pack.mods;
	roomDescription.hostAccountDisplayName = pack.hostAccountDisplayName;
	roomDescription.description = "";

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
	if(canPreviewLocalPreparation)
	{
		const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
		if(LanModArchiveCache::hasApprovedHostOffer(userData, selectedHost.approvedHostModsSha256))
		{
			const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(hostMods);
			const auto available = ModVerificationInfo::inspectHostArchiveAvailability(statuses, hostArchives, userData);
			if(!available.empty() && std::all_of(available.begin(), available.end(),
				[](const auto & entry){ return entry.second == LanArchivePreviewState::VERIFIED_IN_CACHE; }))
				lanArchiveApprovedHostOffer = selectedHost.approvedHostModsSha256;
		}
	}
	ENGINE->windows().createAndPushWindow<GlobalLobbyRoomWindow>(
		roomDescription,
		[this, hostMods, hostArchives, canPreviewLocalPreparation, selectedHost]()
		{
			if(canPreviewLocalPreparation)
			{
				const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(hostMods);
				const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
				bool relaunchPrepared = false;
				try
				{
					if(plan && plan->requiresChanges())
						relaunchPrepared = GAME->libraries().lanSession().prepareInstalledOnlyLanSession(hostMods, selectedHost);
					else if(!plan)
					{
						// A cached ZIP is not an authorization to execute unknown scripts.
						// "Prepare host mods" asks for explicit trust first.
						if(lanArchiveApprovedHostOffer == selectedHost.approvedHostModsSha256)
							relaunchPrepared = GAME->libraries().lanSession().prepareCachedLanSession(hostMods, hostArchives, selectedHost);
						if(!relaunchPrepared)
						{
							CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanPreparationFailed"), {});
							return;
						}
					}
				}
				catch(const std::exception & e)
				{
					logNetwork->error("Unable to prepare LAN mods for controlled relaunch: %s", e.what());
					CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanPreparationFailed"), {});
					return;
				}
				if(relaunchPrepared)
					throw GameShutdownException();
			}
			ENGINE->windows().popWindows(1);
			if(onLobbyPreviewJoin)
				onLobbyPreviewJoin();
		},
		[this]()
		{
			cancelLanArchiveDownload();
			// A cancelled post-relaunch preview must not leave the temporary LAN preset active.
			if(GAME)
			{
				try
				{
					if(GAME->libraries().lanSession().restoreLanSession())
						restartAfterRestoringLanMods();
				}
				catch(const std::exception & e)
				{
					logNetwork->error("Unable to restore LAN mod preset after preview cancellation: %s", e.what());
				}
			}
			ENGINE->windows().popWindows(1);
			// Also close the CSimpleJoinScreen that was underneath the preview
			if(auto w = ENGINE->windows().topWindow<CSimpleJoinScreen>())
				ENGINE->windows().popWindows(1);
		},
		canPreviewLocalPreparation, hostArchives,
		[this, hostMods, hostArchives]()
		{
			const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(hostMods);
			const auto available = ModVerificationInfo::inspectHostArchiveAvailability(statuses, hostArchives,
				std::filesystem::path(VCMIDirs::get().userDataPath().native()));
			const auto bytes = ModVerificationInfo::estimateUncachedArchiveBytes(available, hostArchives);
			std::string question = LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadConsent")
				+ "\n" + std::to_string((bytes + 1023) / 1024) + " KiB";
			// Trust approval must identify the actual host packages, not just their combined size.
			// Include cached archives too: a cache hit alone does not authorize first-time execution.
			for(const auto & description : ModVerificationInfo::describeLanArchiveConsent(hostMods, available, hostArchives))
				question += "\n" + description;
			CInfoWindow::showYesNoDialog(question, {},
				[this, hostMods, hostArchives]()
				{
					if(!beginLanArchiveDownload(hostMods, hostArchives))
						CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadFailed"), {});
				}, []() {});
		});

	// The player approved this LAN room before relaunch. The host may have changed.
	// Continue only if the fresh preview permits joining without further changes.
	if(resumeApprovedJoin)
	{
		if(auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>())
		{
			const bool unchangedHostMods = approvedHostModsSha256.empty()
				|| (canPreviewLocalPreparation
					&& ModVerificationInfo::fingerprintLanHostOffer(hostMods, hostArchives) == approvedHostModsSha256);
			if(!unchangedHostMods || !room->joinIfCompatible())
			{
				// The approved host may have changed while the client was restarting.
				// Do not leave the temporary LAN preset active after a rejected rejoin.
				try
				{
					if(GAME->libraries().lanSession().restoreLanSession())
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
			}
		}
	}
}
