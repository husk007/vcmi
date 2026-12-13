/*
 * CMainMenu.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "CMainMenu.h"

#include "../../lib/network/NetworkDiscovery.h"
#include "../../lib/network/NetworkDiscoveryProtocol.h"
#include "CCampaignScreen.h"
#include "CHighScoreScreen.h"
#include "CreditsScreen.h"

#include "../lobby/CBonusSelection.h"
#include "../lobby/CSelectionBase.h"
#include "../lobby/CLobbyScreen.h"
#include "media/IMusicPlayer.h"
#include "media/IVideoPlayer.h"
#include "../gui/CursorHandler.h"
#include "../windows/GUIClasses.h"
#include "../GameEngine.h"
#include "../GameInstance.h"
#include "events/InputHandler.h"
#include "../gui/ShortcutHandler.h"
#include "../gui/Shortcut.h"
#include "../gui/WindowHandler.h"
#include "render/Canvas.h"
#include "../globalLobby/GlobalLobbyLoginWindow.h"
#include "../globalLobby/GlobalLobbyClient.h"
#include "../globalLobby/GlobalLobbyWindow.h"
#include "../widgets/CComponent.h"
#include "../widgets/Buttons.h"
#include "../widgets/CTextInput.h"
#include "../widgets/MiscWidgets.h"
#include "../widgets/ObjectLists.h"
#include "../widgets/TextControls.h"
#include "../widgets/VideoWidget.h"
#include "../windows/InfoWindows.h"
#include "../windows/wiki/WikiWindow.h"
#include "../CServerHandler.h"

#include "../CPlayerInterface.h"
#include "../Client.h"
#include "../CMT.h"

#include "../../lib/texts/CGeneralTextHandler.h"
#include "../../lib/campaign/CampaignHandler.h"
#include "../../lib/filesystem/Filesystem.h"
#include "../../lib/filesystem/CCompressedStream.h"
#include "../../lib/mapping/CMapInfo.h"
#include "../../lib/modding/CModHandler.h"
#include "../../lib/modding/ModDescription.h"
#include "../../lib/modding/ModVerificationInfo.h"
#include "../../lib/VCMIDirs.h"
#include "../../lib/CStopWatch.h"
#include "../../lib/CThreadHelper.h"
#include "../../lib/CConfigHandler.h"
#include "../../lib/GameConstants.h"
#include "../../lib/CRandomGenerator.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/json/JsonUtils.h"


ISelectionScreenInfo * SEL = nullptr;

CMenuScreen::CMenuScreen(const JsonNode & configNode)
	: CWindowObject(BORDERED), config(configNode)
{
	addUsedEvents(KEYBOARD);

	for(const JsonNode & node : config["items"].Vector())
		menuNameToEntry.push_back(node["name"].String());

	//Hardcoded entry
	menuNameToEntry.push_back("credits");

	buildMenu();
}

void CMenuScreen::buildMenu()
{
	OBJECT_CONSTRUCTION;

	const auto& bgConfig = config["background"];
	if (bgConfig.isVector())
		background = std::make_shared<CPicture>(ImagePath::fromJson(*RandomGeneratorUtil::nextItem(bgConfig.Vector(), CRandomGenerator::getDefault())));

	if (bgConfig.isString())
		background = std::make_shared<CPicture>(ImagePath::fromJson(bgConfig));

	if(config["scalable"].Bool())
		background->scaleTo(ENGINE->screenDimensions());

	pos = background->center();

	for (const JsonNode& node : config["images"].Vector())
	{
		auto image = std::make_shared<CPicture>(ImagePath::fromJson(*RandomGeneratorUtil::nextItem(node["name"].Vector(), CRandomGenerator::getDefault())), adjustNegativeCoordinate(node["x"].Integer(), node["y"].Integer()));
		images.push_back(image);
	}

	if(!config["video"].isNull())
	{
		Point videoPosition = adjustNegativeCoordinate(config["video"]["x"].Integer(), config["video"]["y"].Integer());
		videoPlayer = std::make_shared<VideoWidget>(videoPosition, VideoPath::fromJson(config["video"]["name"]), false);
	}

	tabs = std::make_shared<CTabbedInt>(std::bind(&CMenuScreen::createTab, this, _1));
	if(config["video"].isNull())
		tabs->setRedrawParent(true);
}

void CMenuScreen::onScreenResize()
{
	// deactivate before rebuilding, otherwise activate() of new children bypasses virtual dispatch
	bool wasActive = isActive();
	if(wasActive)
		deactivate();

	size_t activeTab = tabs->getActive();

	tabs.reset();
	videoPlayer.reset();
	images.clear();
	background.reset();

	buildMenu();
	tabs->setActive(activeTab);

	if(wasActive)
		activate();
}

std::shared_ptr<CIntObject> CMenuScreen::createTab(size_t index)
{
	if(config["items"].Vector().size() == index)
		return std::make_shared<CreditsScreen>(this->pos);
	else
		return std::make_shared<CMenuEntry>(this, config["items"].Vector()[index]);
}

void CMenuScreen::show(Canvas & to)
{
	// TODO: avoid excessive redraws
	CIntObject::showAll(to);
}

void CMenuScreen::activate()
{
	CIntObject::activate();
}

void CMenuScreen::switchToTab(size_t index)
{
	tabs->setActive(index);
}

void CMenuScreen::switchToTab(std::string name)
{
	switchToTab(vstd::find_pos(menuNameToEntry, name));
}

size_t CMenuScreen::getActiveTab() const
{
	return tabs->getActive();
}
void CMenuScreen::keyPressed(EShortcut key)
{
	if(key == EShortcut::ADVENTURE_OPEN_WIKI)
		ENGINE->windows().createAndPushWindow<WikiWindow>(WikiWindow::Style::BLUE);
}
//function for std::string -> std::function conversion for main menu
static std::function<void()> genCommand(CMenuScreen * menu, std::vector<std::string> menuType, const std::string & string)
{
	static const std::vector<std::string> commandType = {"to", "campaigns", "start", "load", "exit", "highscores", "wiki"};

	static const std::vector<std::string> gameType = {"single", "multi", "campaign", "tutorial", "battle"};

	std::list<std::string> commands;
	boost::split(commands, string, boost::is_any_of("\t "));

	if(!commands.empty())
	{
		size_t index = std::find(commandType.begin(), commandType.end(), commands.front()) - commandType.begin();
		commands.pop_front();
		if(index > 3 || !commands.empty())
		{
			switch(index)
			{
			case 0: //to - switch to another tab, if such tab exists
			{
				size_t index2 = std::find(menuType.begin(), menuType.end(), commands.front()) - menuType.begin();
				if(index2 != menuType.size())
					return std::bind((void(CMenuScreen::*)(size_t))&CMenuScreen::switchToTab, menu, index2);
				break;
			}
			case 1: //open campaign selection window
			{
				return std::bind(&CMainMenu::openCampaignScreen, GAME->mainmenu(), commands.front());
				break;
			}
			case 2: //start
			{
				switch(std::find(gameType.begin(), gameType.end(), commands.front()) - gameType.begin())
				{
				case 0:
					return []() { CMainMenu::openLobby(ESelectionScreen::newGame, true, {}, ELoadMode::NONE, false); };
				case 1:
					return []() { ENGINE->windows().createAndPushWindow<CMultiMode>(ESelectionScreen::newGame); };
				case 2:
					return []() { CMainMenu::openLobby(ESelectionScreen::campaignList, true, {}, ELoadMode::NONE, false); };
				case 3:
					return []() { CMainMenu::startTutorial(); };
				case 4:
					return []() { CMainMenu::openLobby(ESelectionScreen::newGame, true, {}, ELoadMode::NONE, true); };
				}
				break;
			}
			case 3: //load
			{
				switch(std::find(gameType.begin(), gameType.end(), commands.front()) - gameType.begin())
				{
				case 0:
					return []() { CMainMenu::openLobby(ESelectionScreen::loadGame, true, {}, ELoadMode::SINGLE, false); };
				case 1:
					return []() { ENGINE->windows().createAndPushWindow<CMultiMode>(ESelectionScreen::loadGame); };
				case 2:
					return []() { CMainMenu::openLobby(ESelectionScreen::loadGame, true, {}, ELoadMode::CAMPAIGN, false); };
				case 3:
					return []() { CMainMenu::openLobby(ESelectionScreen::loadGame, true, {}, ELoadMode::TUTORIAL, false); };

				}
			}
			break;
			case 4: //exit
			{
				return []() { CInfoWindow::showYesNoDialog(LIBRARY->generaltexth->allTexts[69], std::vector<std::shared_ptr<CComponent>>(), [](){GAME->onShutdownRequested(false);}, 0, PlayerColor(1)); };
			}
			break;
			case 5: //highscores
			{
				return []() { CMainMenu::openHighScoreScreen(); };
			}
			case 6: //wiki
			{
				return []() { ENGINE->windows().createAndPushWindow<WikiWindow>(WikiWindow::Style::BLUE); };
			}
			}
		}
	}
	logGlobal->error("Failed to parse command: %s", string);
	return std::function<void()>();
}

std::shared_ptr<CButton> CMenuEntry::createButton(CMenuScreen * parent, const JsonNode & button)
{
	std::function<void()> command = genCommand(parent, parent->menuNameToEntry, button["command"].String());

	std::pair<std::string, std::string> help;
	if(!button["help"].isNull())
	{
		if(button["help"].isNumber() && button["help"].Float() > 0)
			help = LIBRARY->generaltexth->zelp[(size_t)button["help"].Float()];
		if(button["help"].isString() && !button["help"].String().empty())
			help = {"", LIBRARY->generaltexth->translate(button["help"].String())};
	}	

	Point point = adjustNegativeCoordinate(button["x"].Integer(), button["y"].Integer());
	EShortcut shortcut = ENGINE->shortcuts().findShortcut(button["shortcut"].String());

	if (shortcut == EShortcut::NONE && !button["shortcut"].String().empty())
		logGlobal->warn("Unknown shortcut '%s' found when loading main menu config!", button["shortcut"].String());

	auto result = std::make_shared<CButton>(point, AnimationPath::fromJson(button["name"]), help, command, shortcut);

	if (button["center"].Bool())
		result->moveBy(Point(-result->pos.w/2, -result->pos.h/2));

	return result;
}

CMenuEntry::CMenuEntry(CMenuScreen * parent, const JsonNode & config)
{
	OBJECT_CONSTRUCTION;
	setRedrawParent(true);
	pos = parent->pos;

	for(const JsonNode & node : config["images"].Vector())
		images.push_back(CMainMenu::createPicture(node));

	for (const JsonNode& node : config["buttons"].Vector())
	{
		auto tokens = node["command"].String().find(' ');
		std::pair<std::string, std::string> commandParts = {
			node["command"].String().substr(0, tokens),
			(tokens == std::string::npos) ? "" : node["command"].String().substr(tokens + 1)
		};

		if (commandParts.first == "campaigns")
		{
			const auto& campaign = CMainMenuConfig::get().getCampaigns()[commandParts.second];

			if (!campaign.isStruct())
			{
				logGlobal->warn("Campaign set %s not found", commandParts.second);
				continue;
			}

			bool fileExists = false;
			for (const auto& item : campaign["items"].Vector())
			{
				std::string filename = item["file"].String();

				if (CResourceHandler::get()->existsResource(ResourcePath(filename, EResType::CAMPAIGN)))
				{
					fileExists = true;
					break; 
				}
			}

			if (!fileExists)
			{
				logGlobal->warn("No valid files found for campaign set %s", commandParts.second);
				continue;
			}
		}

		buttons.push_back(createButton(parent, node));
		buttons.back()->setHoverable(true);
		buttons.back()->setRedrawParent(true);
	}
}

CMainMenuConfig::CMainMenuConfig()
	: campaignSets(JsonUtils::assembleFromFiles("config/campaignSets.json"))
	, config(JsonPath::builtin("config/mainmenu.json"))
{
	if (!config["scenario-selection"].isStruct())
		// Fallback for 1.6 mods
		if (config["game-select"].Vector().empty())
			handleFatalError("The main menu configuration file mainmenu.json is invalid or corrupted. Please check the file for errors, verify your mod setup, or reinstall VCMI to resolve the issue.", false);
}

const CMainMenuConfig & CMainMenuConfig::get()
{
	static const CMainMenuConfig config;
	return config;
}

const JsonNode & CMainMenuConfig::getConfig() const
{
	return config;
}

const JsonNode & CMainMenuConfig::getCampaigns() const
{
	return campaignSets;
}

CMainMenu::CMainMenu()
{
	pos.w = ENGINE->screenDimensions().x;
	pos.h = ENGINE->screenDimensions().y;

	menu = std::make_shared<CMenuScreen>(CMainMenuConfig::get().getConfig()["window"]);
	OBJECT_CONSTRUCTION;

	const auto& bgConfig = CMainMenuConfig::get().getConfig()["backgroundAround"];

	if (bgConfig.isString())
		backgroundAroundMenu = std::make_shared<CFilledTexture>(ImagePath::fromJson(bgConfig), pos);
	else
		backgroundAroundMenu = std::make_shared<CFilledTexture>(ImagePath::builtin("DIBOXBCK"), pos);
}

CMainMenu::~CMainMenu() = default;

void CMainMenu::playIntroVideos()
{
	auto playVideo = [](std::string video, bool rim, float scaleFactor, std::function<void(bool)> cb){
		if(ENGINE->video().open(VideoPath::builtin(video), scaleFactor))
			ENGINE->windows().createAndPushWindow<VideoWindow>(VideoPath::builtin(video), rim ? ImagePath::builtin("INTRORIM") : ImagePath::builtin(""), true, scaleFactor, [cb](bool skipped){ cb(skipped); });
		else
			cb(true);
	};

	playVideo("3DOLOGO.SMK", false, 1.25, [playVideo, this](bool skipped){
		if(!skipped)
			playVideo("NWCLOGO.SMK", false, 2, [playVideo, this](bool skipped){
				if(!skipped)
					playVideo("H3INTRO.SMK", true, 1, [this](bool skipped){
						playMusic();
					});
				else
					playMusic();
			});
		else
			playMusic();
	});
}

void CMainMenu::playMusic()
{
	ENGINE->music().playMusic(AudioPath::builtin("Music/MainMenu"), true, true);
}

void CMainMenu::activate()
{
	// check if screen was resized while main menu was inactive - e.g. in gameplay mode
	if (pos.dimensions() != ENGINE->screenDimensions())
	{
		onScreenResize();
		menu->onScreenResize();
	}

	CIntObject::activate();
}

void CMainMenu::onScreenResize()
{
	pos.w = ENGINE->screenDimensions().x;
	pos.h = ENGINE->screenDimensions().y;

	backgroundAroundMenu->pos = pos;
}

void CMainMenu::makeActiveInterface()
{
	ENGINE->windows().pushWindow(GAME->mainmenu());
	ENGINE->windows().pushWindow(menu);
	menu->switchToTab(menu->getActiveTab());
}

void CMainMenu::openLobby(ESelectionScreen screenType, bool host, const std::vector<std::string> & names, ELoadMode loadMode, bool battleMode, bool hotseatMode, std::string server, ui16 port, bool lanModPreviewAdvertised, bool autoJoinAfterRelaunch, std::string approvedHostModsSha256, bool installedOnlyApproval)
{
	GAME->server().resetStateForLobby(screenType == ESelectionScreen::newGame ? EStartMode::NEW_GAME : EStartMode::LOAD_GAME, screenType, EServerMode::LOCAL, names);
	GAME->server().loadMode = loadMode;
	GAME->server().hotseatMode = hotseatMode;
	GAME->server().battleMode = battleMode;

	ENGINE->windows().createAndPushWindow<CSimpleJoinScreen>(host, server, port, lanModPreviewAdvertised, autoJoinAfterRelaunch, std::move(approvedHostModsSha256), installedOnlyApproval);
}

void CMainMenu::openCampaignLobby(const std::string & campaignFileName, std::string campaignSet)
{
	auto ourCampaign = CampaignHandler::getCampaign(campaignFileName);
	ourCampaign->campaignSet = campaignSet;
	openCampaignLobby(ourCampaign);
}

void CMainMenu::openCampaignLobby(std::shared_ptr<CampaignState> campaign)
{
	GAME->server().resetStateForLobby(EStartMode::CAMPAIGN, ESelectionScreen::campaignList, EServerMode::LOCAL, {});
	GAME->server().campaignStateToSend = campaign;
	ENGINE->windows().createAndPushWindow<CSimpleJoinScreen>();
}

void CMainMenu::openCampaignScreen(std::string name)
{
	auto const & config = CMainMenuConfig::get().getCampaigns();

	if(!vstd::contains(config.Struct(), name))
	{
		logGlobal->error("Unknown campaign set: %s", name);
		return;
	}

	ENGINE->windows().createAndPushWindow<CCampaignScreen>(config, name);
}

void CMainMenu::startTutorial()
{
	ResourcePath tutorialMap("Maps/Tutorial.tut", EResType::MAP);
	if(!CResourceHandler::get()->existsResource(tutorialMap))
	{
		CInfoWindow::showInfoDialog(LIBRARY->generaltexth->translate("core.genrltxt.742"), std::vector<std::shared_ptr<CComponent>>(), PlayerColor(1));
		return;
	}
		
	auto mapInfo = std::make_shared<CMapInfo>();
	mapInfo->mapInit(tutorialMap.getName());
	CMainMenu::openLobby(ESelectionScreen::newGame, true, {}, ELoadMode::TUTORIAL, false);
	GAME->server().startMapAfterConnection(mapInfo);
}

void CMainMenu::openHighScoreScreen()
{
	ENGINE->windows().createAndPushWindow<CHighScoreScreen>(CHighScoreScreen::HighScorePage::SCENARIO);
	return;
}

std::shared_ptr<CPicture> CMainMenu::createPicture(const JsonNode & config)
{
	return std::make_shared<CPicture>(ImagePath::fromJson(config["name"]), (int)config["x"].Float(), (int)config["y"].Float());
}

CMultiMode::CMultiMode(ESelectionScreen ScreenType)
	: screenType(ScreenType)
{
	OBJECT_CONSTRUCTION;

	background = std::make_shared<CPicture>(ImagePath::builtin("MuPopUpCustom"));
	pos = background->center(); //center, window has size of bg graphic

	const auto& multiplayerConfig = CMainMenuConfig::get().getConfig()["multiplayer"];
	if (multiplayerConfig.isVector() && !multiplayerConfig.Vector().empty())
		picture = std::make_shared<CPicture>(ImagePath::fromJson(*RandomGeneratorUtil::nextItem(multiplayerConfig.Vector(), CRandomGenerator::getDefault())), 16, 77);

	textTitle = std::make_shared<CTextBox>("", Rect(7, 18, 440, 50), 0, FONT_BIG, ETextAlignment::CENTER, Colors::WHITE);
	textTitle->setText(LIBRARY->generaltexth->zelp[263].second);

	auto addresses = ServerDiscovery::ipAddresses();
	textTitleIp = std::make_shared<CTextBox>("", Rect(7, 38, 440, 50), 0, FONT_TINY, ETextAlignment::CENTER, Colors::WHITE);
	textTitleIp->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.ipAddress") + ": " + (addresses.empty() ? LIBRARY->generaltexth->translate("vcmi.mainMenu.ipAddressUnknown") : (addresses.front() + ":" + std::to_string(GAME->server().getLocalPort()))));

	statusBar = CGStatusBar::create(std::make_shared<CPicture>(background->getSurface(), Rect(7, 423, 440, 18), 7, 423));

	buttonHotseat = std::make_shared<CButton>(Point(373, 78 + 57 * 0), AnimationPath::builtin("MUBHOT.DEF"), LIBRARY->generaltexth->zelp[266], std::bind(&CMultiMode::hostTCP, this, EShortcut::MAIN_MENU_HOTSEAT), EShortcut::MAIN_MENU_HOTSEAT);
	buttonLobby = std::make_shared<CButton>(Point(373, 78 + 57 * 1), AnimationPath::builtin("MUBONL.DEF"), LIBRARY->generaltexth->zelp[265], std::bind(&CMultiMode::openLobby, this), EShortcut::MAIN_MENU_LOBBY);

	buttonHost = std::make_shared<CButton>(Point(373, 78 + 57 * 2), AnimationPath::builtin("MUBHOST.DEF"), CButton::tooltip(LIBRARY->generaltexth->translate("vcmi.mainMenu.hostTCP"), ""), std::bind(&CMultiMode::hostTCP, this, EShortcut::MAIN_MENU_HOST_GAME), EShortcut::MAIN_MENU_HOST_GAME);
	buttonJoin = std::make_shared<CButton>(Point(373, 78 + 57 * 3), AnimationPath::builtin("MUBJOIN.DEF"), CButton::tooltip(LIBRARY->generaltexth->translate("vcmi.mainMenu.joinTCP"), ""), std::bind(&CMultiMode::joinTCP, this, EShortcut::MAIN_MENU_JOIN_GAME), EShortcut::MAIN_MENU_JOIN_GAME);

	buttonCancel = std::make_shared<CButton>(Point(373, 380), AnimationPath::builtin("MUBCANC.DEF"), LIBRARY->generaltexth->zelp[288], [this](){ close();}, EShortcut::GLOBAL_CANCEL);
}

void CMultiMode::openLobby()
{
	close();
	GAME->server().getGlobalLobby().activateInterface();
}

void CMultiMode::hostTCP(EShortcut shortcut)
{
	auto savedScreenType = screenType;
	close();
	ENGINE->windows().createAndPushWindow<CMultiPlayers>(getPlayersNames(), savedScreenType, true, ELoadMode::MULTI, shortcut);
}

void CMultiMode::joinTCP(EShortcut shortcut)
{
	auto savedScreenType = screenType;
	close();
	ENGINE->windows().createAndPushWindow<CMultiPlayers>(getPlayersNames(), savedScreenType, false, ELoadMode::MULTI, shortcut);
}

std::vector<std::string> CMultiMode::getPlayersNames()
{
	std::vector<std::string> playerNames;

	std::string playerNameStr = settings["general"]["playerName"].String();
	if (playerNameStr == "Player")
		playerNameStr = LIBRARY->generaltexth->translate("core.genrltxt.434");
	playerNames.push_back(playerNameStr);

	for (const auto & playerName : settings["general"]["multiPlayerNames"].Vector())
	{
		const std::string &nameStr = playerName.String();
		if (!nameStr.empty())
		{
			playerNames.push_back(nameStr);
		}
	}

	return playerNames;
}

void CMultiMode::onNameChange(std::string newText)
{
	Settings name = settings.write["general"]["playerName"];
	name->String() = newText;
}

JoinScreen::JoinScreen(ESelectionScreen ScreenType, const std::vector<std::string> & PlayerNames) :
	screenType(ScreenType), playerNames(PlayerNames)
{
	OBJECT_CONSTRUCTION;

	background = std::make_shared<CPicture>(ImagePath::builtin("MuPopUpCustom"));
	pos = background->center(); //center, window has size of bg graphic

	textTitle = std::make_shared<CTextBox>("", Rect(7, 18, 440, 50), 0, FONT_BIG, ETextAlignment::CENTER, Colors::WHITE);
	textTitle->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.chooseAvailableServers"));

	statusBar = CGStatusBar::create(std::make_shared<CPicture>(background->getSurface(), Rect(7, 423, 440, 18), 7, 423));

	buttonSearch = std::make_shared<CButton>(Point(373, 78 + 57 * 0), AnimationPath::builtin("MUBSRCH.DEF"), LIBRARY->generaltexth->zelp[273], [this](){
		auto savedScreenType = screenType;
		auto savedPlayerNames = playerNames;
		close();
		CMainMenu::openLobby(savedScreenType, false, savedPlayerNames, ELoadMode::MULTI, false);
	}, EShortcut::MAIN_MENU_JOIN_GAME);

	buttonCancel = std::make_shared<CButton>(Point(373, 380), AnimationPath::builtin("MUBCANC.DEF"), LIBRARY->generaltexth->zelp[288], [this](){ close();}, EShortcut::GLOBAL_CANCEL);
}

JoinScreen::~JoinScreen()
{
	if(serverDiscovery)
		serverDiscovery->abort();
}

void JoinScreen::activate()
{
	WindowBase::activate();
	if(serverDiscovery)
		return;

	const auto weakScreen = weak_from_this();
	serverDiscovery = GAME->server().getNetworkHandler().createServerDiscovery([weakScreen](const DiscoveredServer & server)
	{
		if(!ENGINE || weakScreen.expired())
			return;
		ENGINE->dispatchMainThread([weakScreen, server]()
		{
			const auto screen = weakScreen.lock();
			if(!screen || !ENGINE)
				return;
			// Popped windows can remain alive in the disposal list until the frame ends.
			const auto openScreens = ENGINE->windows().findWindows<JoinScreen>();
			if(std::find(openScreens.begin(), openScreens.end(), screen) != openScreens.end())
				screen->onServerDiscovered(server);
		});
	});
	serverDiscovery->start();
}

void JoinScreen::onServerDiscovered(const DiscoveredServer & server)
{
	OBJECT_CONSTRUCTION;

	const auto key = std::make_pair(server.address, server.port);
	if(!server.available)
	{
		discoveredServerEntries.erase(key);
		const auto found = discoveredServerRows.find(key);
		if(found == discoveredServerRows.end())
			return;
		const auto row = found->second;
		discoveredServerRows.erase(found);
		buttonsJoin.erase(buttonsJoin.begin() + row);
		labelsJoin.erase(labelsJoin.begin() + row);
		for(auto & [endpoint, index] : discoveredServerRows)
			if(index > row)
				--index;
		for(size_t index = row; index < buttonsJoin.size(); ++index)
		{
			buttonsJoin[index]->moveBy(Point(0, -25));
			labelsJoin[index]->moveBy(Point(0, -25));
		}
		// Hosts discovered while all rows were occupied can now be displayed.
		const auto waiting = std::find_if(discoveredServerEntries.begin(), discoveredServerEntries.end(),
			[this](const auto & item){ return !discoveredServerRows.contains(item.first); });
		if(waiting != discoveredServerEntries.end())
		{
			const auto entry = *waiting->second;
			onServerDiscovered(entry);
		}
		ENGINE->windows().totalRedraw();
		return;
	}
	const auto labelFor = [](const DiscoveredServer & entry)
	{
		const std::string badge = entry.lanModSyncPreview
			? " [" + LIBRARY->generaltexth->translate("vcmi.mainMenu.lanModPreviewTag") + "]"
			: "";
		return entry.address + ":" + std::to_string(entry.port) + badge;
	};

	// Keep live endpoints even while all visible rows are occupied.
	auto stored = discoveredServerEntries.try_emplace(key, std::make_shared<DiscoveredServer>(server)).first;
	const auto entry = stored->second;
	entry->lanModSyncPreview = LanModDiscovery::retainPreviewCapability(entry->lanModSyncPreview, server.lanModSyncPreview);
	if(const auto found = discoveredServerRows.find(key); found != discoveredServerRows.end())
	{
		labelsJoin[found->second]->setText(labelFor(*entry));
		redraw();
		return;
	}
	if(buttonsJoin.size() >= 12)
		return;
	discoveredServerRows.emplace(key, buttonsJoin.size());
	auto button = std::make_shared<CButton>(Point(174, 114 + buttonsJoin.size() * 25), AnimationPath::builtin("GSPBUT2.DEF"), CButton::tooltip(), [this, entry]{
		auto savedScreenType = screenType;
		auto savedPlayerNames = playerNames;
		close();
		CMainMenu::openLobby(savedScreenType, false, savedPlayerNames, ELoadMode::MULTI, false, false,
			entry->address, entry->port, entry->lanModSyncPreview);
	});
	button->setTextOverlay(LIBRARY->generaltexth->translate("vcmi.mainMenu.join"), FONT_SMALL, Colors::WHITE);
	buttonsJoin.push_back(button);
	labelsJoin.push_back(std::make_shared<CLabel>(107, 124 + labelsJoin.size() * 25, FONT_SMALL, ETextAlignment::CENTER, Colors::WHITE, labelFor(*entry)));
	redraw();
}

CMultiPlayers::CMultiPlayers(const std::vector<std::string>& playerNames, ESelectionScreen ScreenType, bool Host, ELoadMode LoadMode, EShortcut shortcut)
	: host(Host), hotseat(shortcut == EShortcut::MAIN_MENU_HOTSEAT), loadMode(LoadMode), screenType(ScreenType)
{
	OBJECT_CONSTRUCTION;
	background = std::make_shared<CPicture>(ImagePath::builtin("MUHOTSEA.bmp"));
	pos = background->center(); //center, window has size of bg graphic

	std::string textTitleValue;
	std::string textSubtitleValue;
	std::string hotseatText = LIBRARY->generaltexth->allTexts[446];
	std::vector<std::string> hotseatLines;
	boost::split(hotseatLines, hotseatText, boost::is_any_of("\n"));
	if(hotseatLines.size() > 1)
	{
		textSubtitleValue = hotseatLines[1];
	}

	switch (shortcut)
	{
	case EShortcut::MAIN_MENU_HOTSEAT:
		textTitleValue = hotseatLines.empty() ? hotseatText : hotseatLines.front();
		break;
	case EShortcut::MAIN_MENU_HOST_GAME:
		textTitleValue = LIBRARY->generaltexth->translate("vcmi.mainMenu.hostTCP");
		break;
	case EShortcut::MAIN_MENU_JOIN_GAME:
		textTitleValue = LIBRARY->generaltexth->translate("vcmi.mainMenu.joinTCP");
		break;
	}

	textTitle = std::make_shared<CTextBox>(textTitleValue, Rect(25, 10, 315, 30), 0, FONT_BIG, ETextAlignment::CENTER, Colors::WHITE);
	textSubtitle = std::make_shared<CTextBox>(textSubtitleValue, Rect(25, 40, 315, 35), 0, FONT_BIG, ETextAlignment::CENTER, Colors::WHITE);

	for(int i = 0; i < inputNames.size(); i++)
	{
		inputNames[i] = std::make_shared<CTextInput>(Rect(60, 85 + i * 30, 280, 16), background->getSurface());
		inputNames[i]->setCallback(std::bind(&CMultiPlayers::onChange, this, _1));
	}

	buttonOk = std::make_shared<CButton>(Point(95, 338), AnimationPath::builtin("MUBCHCK.DEF"), LIBRARY->generaltexth->zelp[560], std::bind(&CMultiPlayers::enterSelectionScreen, this), EShortcut::GLOBAL_ACCEPT);
	buttonCancel = std::make_shared<CButton>(Point(205, 338), AnimationPath::builtin("MUBCANC.DEF"), LIBRARY->generaltexth->zelp[561], [this](){ close();}, EShortcut::GLOBAL_CANCEL);
	statusBar = CGStatusBar::create(std::make_shared<CPicture>(background->getSurface(), Rect(7, 381, 348, 18), 7, 381));

	for(int i = 0; i < playerNames.size(); i++)
	{
		inputNames[i]->setText(playerNames[i]);
	}

	buttonOk->block(hotseat && countEnteredNames() < 2);
#ifndef VCMI_MOBILE
	inputNames[0]->giveFocus();
#endif
}

size_t CMultiPlayers::countEnteredNames() const
{
	return std::count_if(inputNames.begin(), inputNames.end(), [](const auto & playerName)
	{
		return playerName->getText().length();
	});
}

void CMultiPlayers::onChange(std::string newText)
{
	buttonOk->block(hotseat && countEnteredNames() < 2);
}

namespace
{
void requestLanRootApproval(std::set<TModID> remaining, const std::function<void()> & startHost)
{
	if(remaining.empty())
	{
		startHost();
		return;
	}

	const auto root = *remaining.begin();
	remaining.erase(remaining.begin());
	const auto next = [remaining = std::move(remaining), startHost]()
	{
		requestLanRootApproval(remaining, startHost);
	};
	const auto question = LIBRARY->generaltexth->translate("vcmi.lobby.system.lanApproveNativePublication") + "\n" + root;
	CInfoWindow::showYesNoDialog(question, {}, [root, next]()
	{
		{
			Settings approved = settings.write["server"]["lanShareApprovedRoots"];
			approved->Vector().push_back(JsonNode(root));
		}
		next();
	}, next);
}
}

void CMultiPlayers::enterSelectionScreen()
{
	std::vector<std::string> playerNames;
	for(auto playerName : inputNames)
	{
		if (playerName->getText().length())
			playerNames.push_back(playerName->getText());
	}

	Settings playerName = settings.write["general"]["playerName"];
	Settings multiPlayerNames = settings.write["general"]["multiPlayerNames"];
	multiPlayerNames->Vector().clear();
	if (!playerNames.empty())
	{
		playerName->String() = playerNames.front();
		for (auto playerNameIt = playerNames.begin()+1; playerNameIt != playerNames.end(); playerNameIt++)
		{
			multiPlayerNames->Vector().push_back(JsonNode(*playerNameIt));
		}
	}
	else
	{
		// Without the check the saving crashes directly.
		// When empty reset the player's name. This would translate to it being
		// the default for the next run. But enables deleting players, by just
		// deleting the names, otherwise some UI element should have been added.
		playerName->clear();
	}

	if(hotseat && playerNames.size() < 2)
		return;

	if(!host)
	{
		auto savedScreenType = screenType;
		auto savedPlayerNames = playerNames;
		close();
		ENGINE->windows().createAndPushWindow<JoinScreen>(savedScreenType, savedPlayerNames);
		return;
	}
	const auto startHost = [screen = screenType, playerNames, mode = loadMode, isHotseat = hotseat]()
	{
		CMainMenu::openLobby(screen, true, playerNames, mode, false, isHotseat);
	};
	if(loadMode == ELoadMode::MULTI && !hotseat && !settings["session"]["donotstartserver"].Bool()
		&& LIBRARY && LIBRARY->modh)
	{
		ModCompatibilityInfo activeMods;
		for(const auto & id : LIBRARY->modh->getActiveMods())
			activeMods.emplace(id, LIBRARY->modh->getModInfo(id).getVerificationInfo());
		auto candidates = ModVerificationInfo::findNativeHostPublicationCandidates(activeMods,
			std::filesystem::path(VCMIDirs::get().userDataPath().native()));
		const auto configured = settings["server"]["lanShareApprovedRoots"].convertTo<std::vector<std::string>>();
		std::erase_if(candidates, [&](const auto & id)
		{
			return std::find(configured.begin(), configured.end(), id) != configured.end();
		});
		if(!candidates.empty())
		{
			requestLanRootApproval(std::move(candidates), startHost);
			return;
		}
	}
	startHost();
}

CSimpleJoinScreen::CSimpleJoinScreen(bool host, const std::string & server, ui16 port, bool advertised, bool autoJoin, std::string approvedMods, bool installedOnly)
	: lanModPreviewAdvertised(advertised)
	, autoJoinAfterRelaunch(autoJoin)
	, approvedHostModsSha256(std::move(approvedMods))
	, installedOnlyApproval(installedOnly)
{
	OBJECT_CONSTRUCTION;
	if(!ENGINE->isRoeData())
	{
		background = std::make_shared<CPicture>(ImagePath::builtin("MUDIALOG.bmp")); // address background
		pos = background->center(); //center, window has size of bg graphic (x,y = 396,278 w=232 h=212)

		textTitle = std::make_shared<CTextBox>("", Rect(20, 10, 205, 50), 0, FONT_BIG, ETextAlignment::CENTER, Colors::WHITE);
		inputAddress = std::make_shared<CTextInput>(Rect(25, 68, 175, 16), background->getSurface());
		inputPort = std::make_shared<CTextInput>(Rect(25, 115, 175, 16), background->getSurface());
		buttonOk = std::make_shared<CButton>(Point(26, 142), AnimationPath::builtin("MUBCHCK.DEF"), LIBRARY->generaltexth->zelp[560], std::bind(&CSimpleJoinScreen::connectToServer, this), EShortcut::GLOBAL_ACCEPT);
	}
	if(host && !settings["session"]["donotstartserver"].Bool())
	{
		if(textTitle)
			textTitle->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.serverConnecting"));
		if(buttonOk)
			buttonOk->block(true);
		startConnection();
	}
	else
	{
		if(textTitle)
			textTitle->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.serverAddressEnter"));
		if(inputAddress)
			inputAddress->setCallback(std::bind(&CSimpleJoinScreen::onChange, this, _1));
		if(inputPort)
		{
			inputPort->setCallback(std::bind(&CSimpleJoinScreen::onChange, this, _1));
			inputPort->setFilterNumber(0, 65535);
		}
		if(inputAddress)
			inputAddress->giveFocus();
	}
	if(!ENGINE->isRoeData())
	{
		inputAddress->setText(host ? GAME->server().getLocalHostname() : GAME->server().getRemoteHostname());
		inputPort->setText(std::to_string(host ? GAME->server().getLocalPort() : GAME->server().getRemotePort()));
		onChange({});

		buttonCancel = std::make_shared<CButton>(Point(142, 142), AnimationPath::builtin("MUBCANC.DEF"), LIBRARY->generaltexth->zelp[561], std::bind(&CSimpleJoinScreen::leaveScreen, this), EShortcut::GLOBAL_CANCEL);
		statusBar = CGStatusBar::create(std::make_shared<CPicture>(background->getSurface(), Rect(7, 186, 218, 18), 7, 186));
	}

	if(!server.empty())
	{
		if(inputAddress && inputPort)
		{
			inputAddress->setText(server);
			inputPort->setText(std::to_string(port));
			onChange({});
		}
		// Discovery, CLI and controlled relaunch supply the endpoint directly.
		// The address widgets are not created with RoE data.
		connectToEndpoint(server, port);
	}
}

void CSimpleJoinScreen::connectToServer()
{
	if(!inputAddress || !inputPort)
		return;
	const auto port = LanModDiscovery::parsePort(inputPort->getText());
	if(port)
		connectToEndpoint(inputAddress->getText(), *port);
}

void CSimpleJoinScreen::connectToEndpoint(const std::string & address, ui16 port)
{
	if(GAME->server().getState() != EClientState::NONE
		|| !LanModDiscovery::isValidRemoteHostText(address) || port == 0)
		return;
	if(textTitle)
		textTitle->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.serverConnecting"));
	if(buttonOk)
		buttonOk->block(true);
	ENGINE->input().stopTextInput();

	startConnection(address, port);
}

void CSimpleJoinScreen::leaveScreen()
{
	textTitle->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.serverClosing"));
	if(buttonOk)
		buttonOk->block(true);
	if(buttonCancel)
		buttonCancel->block(true);
	if(GAME->server().cancelPendingRemoteJoin())
		return;
	if(LIBRARY && LIBRARY->modh)
	{
		try
		{
			// Restoring the preset on disk does not unload LAN assets already
			// loaded by the current process. Cancel must return to personal mods.
			if(LIBRARY->modh->restoreLanSession())
				CServerHandler::restartAfterRestoringLanMods();
		}
		catch(const std::exception & e)
		{
			logGlobal->error("Unable to restore LAN mod preset after cancelling join: %s", e.what());
		}
	}
	GAME->server().setState(EClientState::CONNECTION_CANCELLED);
	close();
}

void CSimpleJoinScreen::onChange(const std::string & newText)
{
	if(buttonOk)
		buttonOk->block(GAME->server().getState() != EClientState::NONE
			|| !LanModDiscovery::isValidRemoteHostText(inputAddress->getText())
			|| !LanModDiscovery::parsePort(inputPort->getText()));
}

void CSimpleJoinScreen::startConnection(const std::string & addr, ui16 port)
{
	if(addr.empty())
	{
		GAME->server().startLocalServerAndConnect(false);
	}
	else
	{
		// Direct-IP joins negotiate the same optional preview as broadcast-discovered hosts.
		// No response from an older host preserves the legacy lobby packet flow.
		// A discovered host or saved relaunch target may now point to a legacy server.
		// Only send the opt-in TCP query after a fresh UDP capability check.
		const bool supportsLanPreview = ServerDiscovery::probeHostPreview(addr, port);
		if(lanModPreviewAdvertised && !supportsLanPreview)
			logGlobal->info("LAN host %s:%d no longer advertises mod sync; using legacy preview", addr, port);
		GAME->server().startLobbyPreview(addr, port, [addr, port]()
		{
			GAME->server().connectToServer(addr, port);
		}, supportsLanPreview, autoJoinAfterRelaunch, approvedHostModsSha256, false, std::nullopt, installedOnlyApproval);
	}
}

CLoadingScreen::CLoadingScreen()
	: CLoadingScreen(getBackground())
{
}

CLoadingScreen::CLoadingScreen(ImagePath background)
	: CWindowObject(BORDERED, background)
{
	OBJECT_CONSTRUCTION;

	addUsedEvents(TIME);

	ENGINE->music().stopMusic(5000);

	const auto& conf = CMainMenuConfig::get().getConfig()["loading"];

	const auto& backgroundConfig = conf["background"];
	if (!backgroundConfig.Vector().empty())
		backimg = std::make_shared<CPicture>(ImagePath::fromJson(*RandomGeneratorUtil::nextItem(backgroundConfig.Vector(), CRandomGenerator::getDefault())));

	for (const JsonNode& node : conf["images"].Vector())
	{
		auto image = std::make_shared<CPicture>(ImagePath::fromJson(*RandomGeneratorUtil::nextItem(node["name"].Vector(), CRandomGenerator::getDefault())), Point(node["x"].Integer(), node["y"].Integer()));
		images.push_back(image);
	}

	const auto& loadframeConfig = conf["loadframe"];
	if (loadframeConfig.isStruct())
	{
		loadFrame = std::make_shared<CPicture>(
			ImagePath::fromJson(*RandomGeneratorUtil::nextItem(loadframeConfig["name"].Vector(), CRandomGenerator::getDefault())),
			loadframeConfig["x"].Integer(),
			loadframeConfig["y"].Integer()
			);
	}

	const auto& loadbarConfig = conf["loadbar"];
	if (loadbarConfig.isStruct())
	{
		AnimationPath loadbarPath = AnimationPath::fromJson(*RandomGeneratorUtil::nextItem(loadbarConfig["name"].Vector(), CRandomGenerator::getDefault()));
		const int posx = loadbarConfig["x"].Integer();
		const int posy = loadbarConfig["y"].Integer();
		const int blockSize = loadbarConfig["size"].Integer();
		const int blocksAmount = loadbarConfig["amount"].Integer();
		for (int i = 0; i < blocksAmount; ++i) 
		{
			progressBlocks.push_back(std::make_shared<CAnimImage>(loadbarPath, i, 0, posx + i * blockSize, posy));
			progressBlocks.back()->deactivate();
			progressBlocks.back()->visible = false;
		}
	}
}

CLoadingScreen::~CLoadingScreen()
{
}

void CLoadingScreen::tick(uint32_t msPassed)
{
	if(!progressBlocks.empty())
	{
		int status = float(get()) / 255.f * progressBlocks.size();
		
		for(int i = 0; i < status; ++i)
		{
			progressBlocks.at(i)->activate();
			progressBlocks.at(i)->visible = true;
		}
	}
}

ImagePath CLoadingScreen::getBackground()
{
	ImagePath fname = ImagePath::builtin("loadbar");
	const auto & conf = CMainMenuConfig::get().getConfig()["loading"];

	if(conf.isStruct())
	{
		if(conf["background"].isVector())
			return ImagePath::fromJson(*RandomGeneratorUtil::nextItem(conf["background"].Vector(), CRandomGenerator::getDefault()));
		
		if(conf["background"].isString())
			return ImagePath::fromJson(conf["background"]);
		
		return fname;
	}
	
	if(conf.isVector() && !conf.Vector().empty())
		return ImagePath::fromJson(*RandomGeneratorUtil::nextItem(conf.Vector(), CRandomGenerator::getDefault()));
	
	return fname;
}
