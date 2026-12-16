/*
 * GlobalLobbyRoomWindow.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */

#include "StdInc.h"
#include "GlobalLobbyRoomWindow.h"

#include "GlobalLobbyClient.h"
#include "GlobalLobbyDefines.h"
#include "GlobalLobbyWindow.h"

#include "../CServerHandler.h"
#include "../GameEngine.h"
#include "../GameInstance.h"
#include "../gui/Shortcut.h"
#include "../gui/WindowHandler.h"
#include "../mainmenu/CMainMenu.h"
#include "../widgets/Buttons.h"
#include "../widgets/Images.h"
#include "../widgets/TextControls.h"
#include "../widgets/GraphicalPrimitiveCanvas.h"
#include "../widgets/ObjectLists.h"

#include "../../lib/modding/CModHandler.h"
#include "../../lib/modding/ModDescription.h"
#include "../../lib/modding/LanModArchiveCache.h"
#include "../../lib/modding/LanRelaunchSupport.h"
#include "../../lib/VCMIDirs.h"
#include "../../lib/texts/CGeneralTextHandler.h"
#include "../../lib/texts/MetaString.h"
#include "../../lib/GameLibrary.h"

GlobalLobbyRoomAccountCard::GlobalLobbyRoomAccountCard(const GlobalLobbyAccount & accountDescription)
{
	OBJECT_CONSTRUCTION;
	pos.w = 130;
	pos.h = 40;
	backgroundOverlay = std::make_shared<TransparentFilledRectangle>(Rect(0, 0, pos.w, pos.h), ColorRGBA(0, 0, 0, 128), ColorRGBA(64, 64, 64, 64), 1);
	labelName = std::make_shared<CLabel>(5, 10, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::WHITE, accountDescription.displayName, 120);
	labelStatus = std::make_shared<CLabel>(5, 30, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW, accountDescription.status);
}

GlobalLobbyRoomModCard::GlobalLobbyRoomModCard(const GlobalLobbyRoomModInfo & modInfo)
{
	const std::map<ModVerificationStatus, std::string> statusToString = {
		{ ModVerificationStatus::NOT_INSTALLED, "missing" },
		{ ModVerificationStatus::DISABLED, "disabled" },
		{ ModVerificationStatus::EXCESSIVE, "excessive" },
		{ ModVerificationStatus::VERSION_MISMATCH, "version" },
		{ ModVerificationStatus::FULL_MATCH, "compatible" }
	};

	OBJECT_CONSTRUCTION;
	pos.w = 200;
	pos.h = 64;
	backgroundOverlay = std::make_shared<TransparentFilledRectangle>(Rect(0, 0, pos.w, pos.h), ColorRGBA(0, 0, 0, 128), ColorRGBA(64, 64, 64, 64), 1);

	labelName = std::make_shared<CLabel>(5, 6, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::WHITE, modInfo.modName, 190);
	labelModId = std::make_shared<CLabel>(5, 22, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW, modInfo.modId, 120);
	labelVersion = std::make_shared<CLabel>(195, 22, FONT_SMALL, ETextAlignment::CENTERRIGHT, Colors::YELLOW, modInfo.version);
	auto statusColor = Colors::RED;
	if(modInfo.status == ModVerificationStatus::FULL_MATCH)
		statusColor = ColorRGBA(128, 128, 128);
	else if(modInfo.status == ModVerificationStatus::DISABLED || modInfo.status == ModVerificationStatus::EXCESSIVE)
		statusColor = Colors::YELLOW;
	std::string statusText = LIBRARY->generaltexth->translate(modInfo.contentMismatch
		? "vcmi.lobby.preview.lanContentMismatch" : "vcmi.lobby.mod.state." + statusToString.at(modInfo.status));
	if(!modInfo.archiveStatusTextId.empty())
		statusText += " / " + LIBRARY->generaltexth->translate(modInfo.archiveStatusTextId);
	labelStatus = std::make_shared<CLabel>(5, 39, FONT_SMALL, ETextAlignment::CENTERLEFT, statusColor, statusText, 190);
	if(!modInfo.lanActionTextId.empty())
		labelAction = std::make_shared<CLabel>(5, 52, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW,
			LIBRARY->generaltexth->translate(modInfo.lanActionTextId), 190);
}

static std::string getJoinRoomErrorMessage(const GlobalLobbyRoom & roomDescription, const std::vector<GlobalLobbyRoomModInfo> & modVerificationList)
{
	bool publicRoom = roomDescription.statusID == "public";
	bool privateRoom = roomDescription.statusID == "private";
	bool openRoom = roomDescription.statusID == "open";
	bool gameStarted = !publicRoom && !privateRoom && !openRoom;
	bool alreadyInRoom = GAME->server().inGame();

	if (alreadyInRoom)
		return "vcmi.lobby.preview.error.playing";

	if (roomDescription.statusID == "groupTooLarge")
		return "vcmi.lobby.preview.error.groupTooLarge";

	if (roomDescription.statusID == "full")
		return "vcmi.lobby.preview.error.full";

	if (gameStarted)
		return "vcmi.lobby.preview.error.busy";

	CModVersion localVersion = CModVersion::fromString(VCMI_VERSION_STRING);
	CModVersion hostVersion = CModVersion::fromString(roomDescription.gameVersion);

	// 1.5.X can play with each other, but not with 1.X.Y
	if (localVersion.major != hostVersion.major || localVersion.minor != hostVersion.minor)
		return "vcmi.lobby.preview.error.version";

	if (roomDescription.playerLimit > 0 && roomDescription.participants.size() >= roomDescription.playerLimit)
		return "vcmi.lobby.preview.error.full";

	if (privateRoom)
	{
		bool hasInvite = GAME->server().getGlobalLobby().isInvitedToRoom(roomDescription.gameRoomID);
		if(!hasInvite)
			return "vcmi.lobby.preview.error.invite";
	}

	for(const auto & mod : modVerificationList)
	{
		switch (mod.status)
		{
			case ModVerificationStatus::NOT_INSTALLED:
			case ModVerificationStatus::DISABLED:
			case ModVerificationStatus::EXCESSIVE:
			case ModVerificationStatus::VERSION_MISMATCH:
				return "vcmi.lobby.preview.error.mods";
			case ModVerificationStatus::FULL_MATCH:
				break;
			default:
				assert(0);
		}
	}
	return "";
}

GlobalLobbyRoomWindow::GlobalLobbyRoomWindow(const GlobalLobbyRoom & roomDescription, std::function<void()> onJoin, std::function<void()> onCancel,
	bool lanPreview, ModArchiveManifest hostArchives, std::function<void(bool)> onDownload, std::function<void()> onRefresh)
	: CWindowObject(BORDERED)
	, onJoinCallback(onJoin)
	, onCancelCallback(onCancel)
	, onDownloadCallback(onDownload)
{
	OBJECT_CONSTRUCTION;

	pos.w = 400;
	pos.h = 400;

	const auto modStatuses = lanPreview ? LIBRARY->modh->verifyLanModList(roomDescription.modList)
		: ModVerificationInfo::verifyListAgainstLocalMods(roomDescription.modList);
	const auto localPlan = lanPreview ? ModVerificationInfo::buildInstalledOnlyPlan(modStatuses) : std::nullopt;
	// Rehash each required root at most once, even when several missing submods
	// refer to the same host package. Reuse this result for cards and totals.
	const LanArchivePreview archiveAvailability = lanPreview
		? ModVerificationInfo::inspectHostArchiveAvailability(modStatuses, hostArchives,
			std::filesystem::path(VCMIDirs::get().userDataPath().native()))
		: LanArchivePreview{};
	const auto installedMods = lanPreview ? LIBRARY->modh->getAllMods() : std::vector<TModID>{};
	bool completeHostOffer = false;
	bool installedOnlyResolutionFailed = false;
	bool installedOnlyPlanAvailable = false;
#if defined(VCMI_LAN_RELAUNCH_SUPPORTED)
	const auto roomError = getJoinRoomErrorMessage(roomDescription, {});
	bool canPrepareArchives = roomError.empty();
	// Archive-only registration does not consume a playing seat. Ignore only
	// the LAN capacity restriction, not the version or other join restrictions.
	if(lanPreview && onRefresh && roomDescription.statusID == "full" && roomError == "vcmi.lobby.preview.error.full")
	{
		auto roomWithCapacity = roomDescription;
		roomWithCapacity.statusID = "open";
		roomWithCapacity.playerLimit = 0;
		canPrepareArchives = getJoinRoomErrorMessage(roomWithCapacity, {}).empty();
	}
	if(lanPreview)
	{
		if(canPrepareArchives && localPlan && localPlan->requiresChanges())
		{
			installedOnlyPlanAvailable = LIBRARY->modh->canPrepareInstalledOnlyLanSession(*localPlan, roomDescription.modList);
			installedOnlyLanJoinAllowed = roomError.empty() && installedOnlyPlanAvailable;
			installedOnlyResolutionFailed = roomError.empty() && !installedOnlyPlanAvailable;
		}
		if(canPrepareArchives && onDownloadCallback)
			completeHostOffer = ModVerificationInfo::canPrepareMissingHostArchives(
				modStatuses, archiveAvailability, installedMods);
	}
#endif
	for(const auto & modEntry : modStatuses)
	{
		GlobalLobbyRoomModInfo modInfo;
		modInfo.modId = modEntry.first;
		modInfo.status = modEntry.second;
		if(lanPreview)
		{
			const auto rootId = modEntry.first.substr(0, modEntry.first.find('.'));
			const auto found = archiveAvailability.find(rootId);
			const auto archiveState = found == archiveAvailability.end()
				? LanArchivePreviewState::UNAVAILABLE : found->second;
			const bool privateConflict = ModVerificationInfo::hasPrivateLanModConflict(modEntry.first, modEntry.second, installedMods);
			switch(ModVerificationInfo::getLanPreviewAction(modEntry.second, archiveState, completeHostOffer, installedOnlyPlanAvailable, privateConflict))
			{
				case LanModPreviewAction::ENABLE:
					modInfo.lanActionTextId = "vcmi.lobby.preview.lanActionEnable";
					break;
				case LanModPreviewAction::DISABLE:
					modInfo.lanActionTextId = "vcmi.lobby.preview.lanActionDisable";
					break;
				case LanModPreviewAction::USE_CACHE:
					modInfo.lanActionTextId = "vcmi.lobby.preview.lanActionUseCache";
					break;
				case LanModPreviewAction::DOWNLOAD:
					modInfo.lanActionTextId = "vcmi.lobby.preview.lanActionDownload";
					break;
				case LanModPreviewAction::PRIVATE_CONFLICT:
					modInfo.lanActionTextId = "vcmi.lobby.preview.lanActionPrivateConflict";
					break;
				case LanModPreviewAction::MANUAL:
					modInfo.lanActionTextId = "vcmi.lobby.preview.lanActionManual";
					break;
				case LanModPreviewAction::NONE:
					break;
			}
		}
		if(modEntry.second == ModVerificationStatus::NOT_INSTALLED || modEntry.second == ModVerificationStatus::VERSION_MISMATCH)
		{
			const auto rootId = modEntry.first.substr(0, modEntry.first.find('.'));
			if(const auto found = archiveAvailability.find(rootId); found != archiveAvailability.end())
			{
				if(found->second == LanArchivePreviewState::VERIFIED_IN_CACHE)
					modInfo.archiveStatusTextId = "vcmi.lobby.preview.lanArchiveCached";
				else if(found->second == LanArchivePreviewState::OFFERED_BY_HOST)
					modInfo.archiveStatusTextId = "vcmi.lobby.preview.lanArchiveOffered";
				else if(modEntry.second == ModVerificationStatus::NOT_INSTALLED)
					modInfo.archiveStatusTextId = "vcmi.lobby.preview.lanArchiveUnavailable";
			}
		}
		if (modEntry.second == ModVerificationStatus::EXCESSIVE)
			modInfo.version = LIBRARY->modh->getModInfo(modEntry.first).getVersion().toString();
		else
			modInfo.version = roomDescription.modList.at(modEntry.first).version.toString();
		if(modEntry.second == ModVerificationStatus::VERSION_MISMATCH)
		{
			const auto localVersion = LIBRARY->modh->getModInfo(modEntry.first).getVersion();
			modInfo.contentMismatch = lanPreview && localVersion == roomDescription.modList.at(modEntry.first).version;
			if(modInfo.contentMismatch)
				logGlobal->info("LAN mod preview content mismatch: %s", modEntry.first);
			if(!modInfo.contentMismatch)
				modInfo.version = localVersion.toString() + " -> " + modInfo.version;
		}

		if (modEntry.second == ModVerificationStatus::NOT_INSTALLED)
			modInfo.modName = roomDescription.modList.at(modEntry.first).name;
		else
			modInfo.modName = LIBRARY->modh->getModInfo(modEntry.first).getName();

		modVerificationList.push_back(modInfo);
	}
	std::sort(modVerificationList.begin(), modVerificationList.end(), [](const GlobalLobbyRoomModInfo &a, const GlobalLobbyRoomModInfo &b)
	{ 
		if(a.status == b.status)
			return a.modName < b.modName;

		return a.status < b.status; 
	});

	std::string errorMessage = getJoinRoomErrorMessage(roomDescription, modVerificationList);
	directJoinAllowed = errorMessage.empty();
	installedOnlyLanJoinAllowed = installedOnlyLanJoinAllowed && errorMessage == "vcmi.lobby.preview.error.mods";
	// Cached packages require the same complete offer and explicit trust before joining.
	const bool allowCachedPreparation = completeHostOffer
		&& (errorMessage == "vcmi.lobby.preview.error.mods" || errorMessage == "vcmi.lobby.preview.error.full");
	cachedLanJoinCandidate = allowCachedPreparation;
	cachedLanJoinAllowed = allowCachedPreparation && errorMessage == "vcmi.lobby.preview.error.mods";
	if(cachedLanJoinCandidate)
	{
		cachedLanHostFingerprint = ModVerificationInfo::fingerprintLanHostOffer(roomDescription.modList, hostArchives);
		const auto userData = std::filesystem::path(VCMIDirs::get().userDataPath().native());
		// A cached ZIP is reusable without another consent only when the
		// identical host offer was previously approved by this player.
		cachedLanJoinPrepared = LanModArchiveCache::hasApprovedHostOffer(userData, cachedLanHostFingerprint)
			&& std::all_of(archiveAvailability.begin(), archiveAvailability.end(),
				[](const auto & entry){ return entry.second == LanArchivePreviewState::VERIFIED_IN_CACHE; });
	}
	if(allowCachedPreparation && !cachedLanJoinPrepared && (onRefresh || cachedLanJoinAllowed))
		pos.h += 40;

	filledBackground = std::make_shared<FilledTexturePlayerColored>(Rect(0, 0, pos.w, pos.h));
	labelTitle = std::make_shared<CLabel>( pos.w / 2, 20, FONT_BIG, ETextAlignment::CENTER, Colors::YELLOW, MetaString::createFromTextID("vcmi.lobby.preview.title").toString(&GAME->translator()));

	if(!roomDescription.description.empty())
	{
		MetaString subtitleText;
		if(roomDescription.hostAccountDisplayName.empty())
			subtitleText.appendRawString(roomDescription.description);
		else
		{
			subtitleText.appendTextID("vcmi.lobby.preview.subtitle");
			subtitleText.replaceRawString(roomDescription.description);
			subtitleText.replaceRawString(roomDescription.hostAccountDisplayName);
		}

		labelSubtitle = std::make_shared<CLabel>( pos.w / 2, 40, FONT_MEDIUM, ETextAlignment::CENTER, Colors::YELLOW, subtitleText.toString(&GAME->translator()), 400);
	}

	labelVersionTitle = std::make_shared<CLabel>( 10, 60, FONT_MEDIUM, ETextAlignment::CENTERLEFT, Colors::YELLOW, MetaString::createFromTextID("vcmi.lobby.preview.version").toString(&GAME->translator()));
	labelVersionValue = std::make_shared<CLabel>( 10, 80, FONT_MEDIUM, ETextAlignment::CENTERLEFT, Colors::WHITE, roomDescription.gameVersion);

	buttonJoin = std::make_shared<CButton>(Point(10, 360), AnimationPath::builtin("MuBchck"), CButton::tooltip(), [this](){ this->onJoin(); }, EShortcut::GLOBAL_ACCEPT);
	buttonClose = std::make_shared<CButton>(Point(100, 360), AnimationPath::builtin("MuBcanc"), CButton::tooltip(), [this](){ this->onClose(); }, EShortcut::GLOBAL_CANCEL);
	MetaString joinStatusText;
	// Never offer a partial download that cannot lead to a usable LAN preset.
	// A previously approved, verified offer already has a direct Join action.
	if(allowCachedPreparation && !cachedLanJoinPrepared)
	{
		// Enter opens the trust dialog when Join is unavailable; it does not approve the offer.
		const bool prepareIsDefault = !directJoinAllowed && !installedOnlyLanJoinAllowed;
		if(prepareIsDefault)
			buttonJoin->assignedKey = EShortcut::NONE;
		buttonDownload = std::make_shared<CButton>(Point(190, 360), AnimationPath::builtin("MuBchck"),
			CButton::tooltip(), [this]()
			{
				if(lanTransferInProgress)
				{
					if(!GAME->server().isLanArchiveDownloading())
						return; // Completion is already queued on the GUI thread.
					buttonDownload->block(true);
					buttonClose->block(true); // Wait for pending TCP cancellation to complete.
					GAME->server().cancelLanArchiveDownload(true);
					return;
				}
				pendingLanPreviewAction = {};
				onDownloadCallback(cachedLanJoinAllowed);
			},
			prepareIsDefault ? EShortcut::GLOBAL_ACCEPT : EShortcut::NONE);
		labelDownload = std::make_shared<CLabel>(270, 377, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW,
			LIBRARY->generaltexth->translate(cachedLanJoinAllowed
				? "vcmi.lobby.preview.lanArchivePrepareAndJoinButton" : "vcmi.lobby.preview.lanArchiveDownloadButton"), 120);
		// An open room must also allow prefetching without selecting a playing seat.
		if(cachedLanJoinAllowed)
		{
			buttonPrepareOnly = std::make_shared<CButton>(Point(10, 400), AnimationPath::builtin("MuBchck"),
				CButton::tooltip(), [this](){ pendingLanPreviewAction = {}; onDownloadCallback(false); }, EShortcut::LOBBY_PREPARE_ONLY);
			labelPrepareOnly = std::make_shared<CLabel>(90, 417, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW,
				LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchivePrepareOnlyButton"), 95);
		}
	}
	// Refreshing an unapproved offer must not open the trust dialog or start a transfer.
	if(onRefresh)
	{
		const bool joinAvailable = directJoinAllowed || installedOnlyLanJoinAllowed || allowsPreparedLanJoin();
		const bool refreshIsDefault = !joinAvailable && !buttonDownload;
		if(refreshIsDefault)
			buttonJoin->assignedKey = EShortcut::NONE;
		const int refreshY = buttonDownload ? 400 : 360;
		buttonRefresh = std::make_shared<CButton>(Point(190, refreshY), AnimationPath::builtin("MuBchck"),
			CButton::tooltip(), [this, refresh = std::move(onRefresh)]()
			{
				pendingLanPreviewAction = {};
				refresh();
			},
			refreshIsDefault ? EShortcut::GLOBAL_ACCEPT : EShortcut::LOBBY_REFRESH_PREVIEW);
		labelRefresh = std::make_shared<CLabel>(270, refreshY + 17, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW,
			LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanRefreshButton"), 120);
	}
	if (!errorMessage.empty())
	{
		// The TCP lobby response already carries the host's active mod list.
		// A locally installed mod can now be staged in the recoverable LAN preset.
		// Platforms without a restart mechanism keep Join disabled.
		if(installedOnlyLanJoinAllowed)
		{
			joinStatusText.appendTextID("vcmi.lobby.preview.lanLocalPlan");
			joinStatusText.appendRawString("\n+" + std::to_string(localPlan->activate.size())
				+ " / -" + std::to_string(localPlan->deactivate.size()));
		}
		else if(installedOnlyResolutionFailed)
		{
			joinStatusText.appendTextID("vcmi.lobby.preview.lanLocalResolutionFailed");
		}
		else if(allowCachedPreparation && cachedLanJoinAllowed)
		{
			joinStatusText.appendTextID(cachedLanJoinPrepared
				? "vcmi.lobby.preview.lanApprovedCachedJoinHint"
				: "vcmi.lobby.preview.lanStagedJoinHint");
		}
		else
		{
			joinStatusText.appendTextID("vcmi.lobby.preview.error.header");
			joinStatusText.appendRawString("\n");
			joinStatusText.appendTextID(errorMessage);
			if(allowCachedPreparation && cachedLanJoinPrepared)
			{
				joinStatusText.appendRawString("\n");
				joinStatusText.appendTextID("vcmi.lobby.preview.lanArchiveDownloadDone");
			}
		}
	}
	else
		joinStatusText.appendTextID("vcmi.lobby.preview.allowed");

	if(lanPreview && (errorMessage == "vcmi.lobby.preview.error.mods" || allowCachedPreparation))
	{
		std::size_t offered = 0;
		std::size_t cached = 0;
		for(const auto & [rootId, state] : archiveAvailability)
		{
			if(state != LanArchivePreviewState::UNAVAILABLE)
				++offered;
			if(state == LanArchivePreviewState::VERIFIED_IN_CACHE)
				++cached;
		}
		if(offered)
		{
			joinStatusText.appendRawString("\n");
			joinStatusText.appendTextID("vcmi.lobby.preview.lanArchiveAvailability");
			joinStatusText.appendRawString(" " + std::to_string(offered) + " / " + std::to_string(cached));
			joinStatusText.appendRawString("\n");
			joinStatusText.appendTextID("vcmi.lobby.preview.lanArchiveUncached");
			const auto uncachedBytes = ModVerificationInfo::estimateUncachedArchiveBytes(archiveAvailability, hostArchives);
			joinStatusText.appendRawString(" " + std::to_string((uncachedBytes + 1023) / 1024) + " KiB");
		}
	}

	lanTransferOriginalStatus = joinStatusText.toString(&GAME->translator());
	labelJoinStatus = std::make_shared<CTextBox>(lanTransferOriginalStatus, Rect(10, 280, 150, 70), 0, FONT_SMALL, ETextAlignment::TOPLEFT, Colors::WHITE);

	const auto & createAccountCardCallback = [participants = roomDescription.participants](size_t index) -> std::shared_ptr<CIntObject>
	{
		if(index < participants.size())
			return std::make_shared<GlobalLobbyRoomAccountCard>(participants[index]);
		return std::make_shared<CIntObject>();
	};

	accountListBackground = std::make_shared<TransparentFilledRectangle>(Rect(8, 98, 150, 180), ColorRGBA(0, 0, 0, 64), ColorRGBA(64, 80, 128, 255), 1);
	accountList = std::make_shared<CListBox>(createAccountCardCallback, Point(10, 116), Point(0, 40), 4, roomDescription.participants.size(), 0, 1 | 4, Rect(130, 0, 160, 160));
	accountList->setRedrawParent(true);
	std::string playerCountText = MetaString::createFromTextID("vcmi.lobby.preview.players").toString(&GAME->translator());
	if(roomDescription.playerLimit > 0)
		playerCountText += " (" + std::to_string(roomDescription.participants.size()) + "/" + std::to_string(roomDescription.playerLimit) + ")";
	accountListTitle = std::make_shared<CLabel>(12, 109, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW, playerCountText);

	const auto & createModCardCallback = [this](size_t index) -> std::shared_ptr<CIntObject>
	{
		if(index < modVerificationList.size())
			return std::make_shared<GlobalLobbyRoomModCard>(modVerificationList[index]);
		return std::make_shared<CIntObject>();
	};

	// Reserve the bottom row for Prepare host mods, outside the mod list's input area.
	const int visibleModRows = (buttonDownload || buttonRefresh) ? 4 : 5;
	const int modListHeight = visibleModRows * 64;
	modListBackground = std::make_shared<TransparentFilledRectangle>(Rect(178, 48, 220, modListHeight + 20), ColorRGBA(0, 0, 0, 64), ColorRGBA(64, 80, 128, 255), 1);
	modList = std::make_shared<CListBox>(createModCardCallback, Point(180, 66), Point(0, 64), visibleModRows, modVerificationList.size(), 0, 1 | 4, Rect(200, 0, modListHeight, modListHeight));
	modList->setRedrawParent(true);
	modListTitle = std::make_shared<CLabel>( 182, 59, FONT_SMALL, ETextAlignment::CENTERLEFT, Colors::YELLOW, MetaString::createFromTextID("vcmi.lobby.preview.mods").toString(&GAME->translator()));

	// An offered or even SHA-256 cached package is not approval to execute it.
	// Keep Join blocked until all required archives have been prepared after consent.
	buttonJoin->block(!directJoinAllowed && !installedOnlyLanJoinAllowed && !allowsPreparedLanJoin());
	filledBackground->setPlayerColor(PlayerColor(1));
	center();
	if(installedOnlyLanJoinAllowed)
		logGlobal->info("LAN mod preview ready with installed mods only");
	else if(buttonDownload)
		logGlobal->info(cachedLanJoinAllowed ? "LAN mod preview awaiting explicit archive consent"
			: "LAN mod preview full; awaiting explicit archive consent");
	else if(cachedLanJoinPrepared)
		logGlobal->info(cachedLanJoinAllowed ? "LAN mod preview ready with approved cached archives"
			: "LAN mod preview full; awaiting refresh with approved cached archives");
	else if(installedOnlyPlanAvailable && roomDescription.statusID == "full")
		logGlobal->info("LAN mod preview full; installed mods ready when seats are available");
	else if(buttonRefresh && !directJoinAllowed)
		logGlobal->info("LAN mod preview awaiting refresh");
	else if(lanPreview && directJoinAllowed)
		logGlobal->info("LAN mod preview ready for direct join");
}

GlobalLobbyRoomWindow::GlobalLobbyRoomWindow(GlobalLobbyWindow * window, const std::string & roomUUID)
	: GlobalLobbyRoomWindow(
		GAME->server().getGlobalLobby().getActiveRoomByName(roomUUID),
		[window, roomUUID]() { window->doJoinRoom(roomUUID); })
{
}

void GlobalLobbyRoomWindow::onJoin()
{
	if(!directJoinAllowed && !installedOnlyLanJoinAllowed && !allowsPreparedLanJoin())
		return;
	pendingLanPreviewAction = {};
	if(onJoinCallback)
		onJoinCallback();
}

bool GlobalLobbyRoomWindow::approvePreparedLanJoin(const std::string & hostFingerprint)
{
	if(!cachedLanJoinCandidate || cachedLanHostFingerprint != hostFingerprint)
		return false;
	cachedLanJoinPrepared = true;
	lanTransferInProgress = false;
	if(buttonDownload)
	{
		buttonDownload->block(true);
		buttonDownload->assignedKey = EShortcut::NONE;
		labelDownload->setText(LIBRARY->generaltexth->translate(cachedLanJoinAllowed
			? "vcmi.lobby.preview.lanArchivePrepareAndJoinButton" : "vcmi.lobby.preview.lanArchiveDownloadButton"));
	}
	if(buttonPrepareOnly)
	{
		buttonPrepareOnly->block(true);
		buttonPrepareOnly->assignedKey = EShortcut::NONE;
	}
	buttonJoin->assignedKey = cachedLanJoinAllowed ? EShortcut::GLOBAL_ACCEPT : EShortcut::NONE;
	if(buttonRefresh)
	{
		buttonRefresh->block(false);
		if(!cachedLanJoinAllowed)
			buttonRefresh->assignedKey = EShortcut::GLOBAL_ACCEPT;
	}
	if(cachedLanJoinAllowed)
		labelJoinStatus->setText(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanApprovedCachedJoinHint"));
	else
		labelJoinStatus->setText(lanTransferOriginalStatus + "\n"
			+ LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadDone"));
	buttonJoin->block(!cachedLanJoinAllowed);
	return true;
}

void GlobalLobbyRoomWindow::showLanArchiveProgress(const std::string & hostFingerprint,
	std::size_t prepared, std::size_t total, std::size_t currentPercent)
{
	if(!cachedLanJoinCandidate || cachedLanHostFingerprint != hostFingerprint || !buttonDownload)
		return;
	if(!lanTransferInProgress)
	{
		lanTransferInProgress = true;
		buttonDownload->assignedKey = EShortcut::LOBBY_STOP_DOWNLOAD; // Enter must not accidentally stop a download.
		labelDownload->setText(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveStopButton"));
		buttonDownload->block(false);
		logGlobal->info("LAN archive stop control available");
	}
	if(buttonPrepareOnly)
		buttonPrepareOnly->block(true);
	if(buttonRefresh)
		buttonRefresh->block(true);
	if(currentPercent == 100)
		labelJoinStatus->setText(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveVerifying")
			+ "\n" + std::to_string(prepared + 1) + "/" + std::to_string(total));
	else
		labelJoinStatus->setText(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveDownloadButton")
			+ "\n" + std::to_string(prepared) + "/" + std::to_string(total)
			+ " (" + std::to_string(currentPercent) + "%)");
}

void GlobalLobbyRoomWindow::resetLanArchiveProgress(const std::string & hostFingerprint, bool stopped, bool autoJoin)
{
	if(!lanTransferInProgress || cachedLanHostFingerprint != hostFingerprint)
		return;
	lanTransferInProgress = false;
	const bool explicitPrepareOnlyRetry = !autoJoin && buttonPrepareOnly;
	if(buttonDownload)
	{
		buttonDownload->assignedKey = !explicitPrepareOnlyRetry && !directJoinAllowed && !installedOnlyLanJoinAllowed
			? EShortcut::GLOBAL_ACCEPT : EShortcut::NONE;
		labelDownload->setText(LIBRARY->generaltexth->translate(cachedLanJoinAllowed
			? "vcmi.lobby.preview.lanArchivePrepareAndJoinButton" : "vcmi.lobby.preview.lanArchiveDownloadButton"));
		buttonDownload->block(false);
	}
	if(buttonPrepareOnly)
		buttonPrepareOnly->block(false);
	if(buttonRefresh)
		buttonRefresh->block(false);
	if(stopped)
	{
		buttonClose->block(false);
		labelJoinStatus->setText(LIBRARY->generaltexth->translate(explicitPrepareOnlyRetry
			? "vcmi.lobby.preview.lanArchiveStoppedPrepareOnly" : "vcmi.lobby.preview.lanArchiveStopped"));
	}
	else if(explicitPrepareOnlyRetry)
		labelJoinStatus->setText(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanArchiveFailedPrepareOnly"));
	else
		labelJoinStatus->setText(lanTransferOriginalStatus);
}

void GlobalLobbyRoomWindow::keepLanPrepareOnlyExplicit()
{
	if(buttonPrepareOnly && buttonDownload && !lanTransferInProgress && !cachedLanJoinPrepared)
		buttonDownload->assignedKey = EShortcut::NONE;
}

void GlobalLobbyRoomWindow::joinApprovedLanSession(const std::string & hostFingerprint)
{
	// Popped windows remain alive in WindowHandler::disposed until the next render.
	if(ENGINE && ENGINE->windows().isTopWindow(this)
		&& cachedLanJoinCandidate && cachedLanJoinPrepared && cachedLanHostFingerprint == hostFingerprint)
		onJoin();
}

void GlobalLobbyRoomWindow::showLanPreviewReviewRequired()
{
	labelJoinStatus->setText(LIBRARY->generaltexth->translate("vcmi.lobby.preview.lanReviewRequired")
		+ "\n" + lanTransferOriginalStatus);
	logGlobal->info("LAN fresh preview requires player review");
}

void GlobalLobbyRoomWindow::activate()
{
	CWindowObject::activate();
	queueLanPreviewAction();
}

void GlobalLobbyRoomWindow::queueLanPreviewAction()
{
	if(!pendingLanPreviewAction || !ENGINE)
		return;
	const auto room = ENGINE->windows().topWindow<GlobalLobbyRoomWindow>();
	if(room.get() != this)
		return;
	std::weak_ptr<GlobalLobbyRoomWindow> weakRoom(room);
	ENGINE->dispatchMainThread([weakRoom]()
	{
		const auto current = weakRoom.lock();
		if(!current || !ENGINE || !current->pendingLanPreviewAction)
			return;
		if(!ENGINE->windows().isTopWindow(current.get()))
		{
			logGlobal->info("LAN preview action deferred until preview is visible");
			return; // activate() will queue it again when the covering window closes.
		}
		auto resume = std::move(current->pendingLanPreviewAction);
		current->pendingLanPreviewAction = {};
		resume();
	});
}

void GlobalLobbyRoomWindow::lockLanAutomaticRejoin(std::function<void()> resume)
{
	// Refresh would replace the approved preview while temporary LAN resources are loaded.
	for(const auto & button : {buttonJoin, buttonDownload, buttonPrepareOnly, buttonRefresh})
	{
		if(!button)
			continue;
		button->block(true);
		button->assignedKey = EShortcut::NONE;
	}
	deferLanPreviewAction(std::move(resume));
}

void GlobalLobbyRoomWindow::deferLanPreviewAction(std::function<void()> resume)
{
	pendingLanPreviewAction = std::move(resume);
	queueLanPreviewAction();
}

bool GlobalLobbyRoomWindow::joinIfCompatible()
{
	if(!directJoinAllowed)
		return false;
	onJoin();
	return true;
}

void GlobalLobbyRoomWindow::onClose()
{
	pendingLanPreviewAction = {};
	directJoinAllowed = false;
	installedOnlyLanJoinAllowed = false;
	cachedLanJoinCandidate = false;
	if(onCancelCallback)
	{
		if(lanTransferInProgress)
		{
			buttonClose->block(true);
			if(buttonRefresh)
				buttonRefresh->block(true);
			labelJoinStatus->setText(LIBRARY->generaltexth->translate("vcmi.mainMenu.serverClosing"));
		}
		onCancelCallback();
	}
	else
		close();
}
