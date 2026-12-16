/*
 * GlobalLobbyRoomWindow.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../windows/CWindowObject.h"
#include "../../lib/modding/ModVerificationInfo.h"

class CLabel;
class CTextBox;
class FilledTexturePlayerColored;
class CButton;
class CToggleGroup;
class GlobalLobbyWindow;
class TransparentFilledRectangle;
class CListBox;

struct GlobalLobbyAccount;
struct GlobalLobbyRoom;

struct ModVerificationInfo;

struct GlobalLobbyRoomModInfo
{
	std::string modName;
	std::string modId;
	std::string version;
	ModVerificationStatus status;
	bool contentMismatch = false;
	std::string archiveStatusTextId; // LAN-only host offer or verified cache badge
	std::string lanActionTextId;
};

class GlobalLobbyRoomAccountCard : public CIntObject
{
	std::shared_ptr<TransparentFilledRectangle> backgroundOverlay;
	std::shared_ptr<CLabel> labelName;
	std::shared_ptr<CLabel> labelStatus;

public:
	GlobalLobbyRoomAccountCard(const GlobalLobbyAccount & accountDescription);
};

class GlobalLobbyRoomModCard : public CIntObject
{
	std::shared_ptr<TransparentFilledRectangle> backgroundOverlay;
	std::shared_ptr<CLabel> labelName;
	std::shared_ptr<CLabel> labelModId;
	std::shared_ptr<CLabel> labelStatus;
	std::shared_ptr<CLabel> labelAction;
	std::shared_ptr<CLabel> labelVersion;

public:
	GlobalLobbyRoomModCard(const GlobalLobbyRoomModInfo & modInfo);
};

class GlobalLobbyRoomWindow : public CWindowObject
{
	std::vector<GlobalLobbyRoomModInfo> modVerificationList;
	std::function<void()> onJoinCallback;
	std::function<void()> onCancelCallback;
	std::function<void(bool)> onDownloadCallback;
	bool directJoinAllowed = false;
	bool installedOnlyLanJoinAllowed = false;
	bool cachedLanJoinCandidate = false;
	bool cachedLanJoinAllowed = false;
	bool cachedLanJoinPrepared = false;
	std::string cachedLanHostFingerprint;
	std::string lanTransferOriginalStatus;
	bool lanTransferInProgress = false;
	std::function<void()> pendingLanPreviewAction;

	std::shared_ptr<FilledTexturePlayerColored> filledBackground;
	std::shared_ptr<CLabel> labelTitle;
	std::shared_ptr<CLabel> labelSubtitle;
	std::shared_ptr<CLabel> labelVersionTitle;
	std::shared_ptr<CLabel> labelVersionValue;
	std::shared_ptr<CTextBox> labelJoinStatus;

	std::shared_ptr<CLabel> accountListTitle;
	std::shared_ptr<CLabel> modListTitle;

	std::shared_ptr<TransparentFilledRectangle> accountListBackground;
	std::shared_ptr<TransparentFilledRectangle> modListBackground;

	std::shared_ptr<CListBox> accountList;
	std::shared_ptr<CListBox> modList;

	std::shared_ptr<CButton> buttonJoin;
	std::shared_ptr<CButton> buttonClose;
	std::shared_ptr<CButton> buttonDownload;
	std::shared_ptr<CLabel> labelDownload;
	std::shared_ptr<CButton> buttonPrepareOnly;
	std::shared_ptr<CLabel> labelPrepareOnly;
	std::shared_ptr<CButton> buttonRefresh;
	std::shared_ptr<CLabel> labelRefresh;

	void onJoin();
	void onClose();
	void queueLanPreviewAction();
	void activate() override;

public:
	GlobalLobbyRoomWindow(const GlobalLobbyRoom & roomDescription, std::function<void()> onJoin, std::function<void()> onCancel = nullptr,
		bool lanPreview = false, ModArchiveManifest hostArchives = {}, std::function<void(bool)> onDownload = {},
		std::function<void()> onRefresh = {});
	GlobalLobbyRoomWindow(GlobalLobbyWindow * window, const std::string & roomUUID);
	/// Explain why a requested Join or Prepare stopped at the fresh preview.
	void showLanPreviewReviewRequired();
	/// A retried Prepare only action must not assign Enter to Prepare & join.
	void keepLanPrepareOnlyExplicit();
	/// Run a fresh-preview continuation once this window is visible; manual actions supersede it.
	void deferLanPreviewAction(std::function<void()> resume);
	/// Suspend manual actions and resume the approved rejoin when this preview is visible.
	void lockLanAutomaticRejoin(std::function<void()> resume);
	/// Complete an approved LAN join only if the fresh preview is compatible.
	bool joinIfCompatible();
	bool allowsDirectLanJoin() const { return directJoinAllowed; }
	bool allowsInstalledOnlyLanJoin() const { return installedOnlyLanJoinAllowed; }
	/// Whether this preview owns the completed archive preparation.
	bool matchesLanArchiveOffer(const std::string & fingerprint) const
	{
		return cachedLanJoinCandidate && cachedLanHostFingerprint == fingerprint;
	}
	bool allowsPreparedLanJoin() const { return cachedLanJoinCandidate && cachedLanJoinPrepared && cachedLanJoinAllowed; }
	bool allowsLanArchiveConsent() const { return cachedLanJoinCandidate && !cachedLanJoinPrepared && !lanTransferInProgress && buttonDownload; }
	bool allowsLanArchiveJoinAfterPreparation() const { return cachedLanJoinAllowed; }
	/// Record explicit approval and staging; only unlock Join when seats are available.
	bool approvePreparedLanJoin(const std::string & hostFingerprint);
	/// Continue the approved Join flow from a GUI confirmation after staging completes.
	void joinApprovedLanSession(const std::string & hostFingerprint);
	/// Show actual TCP download progress and prevent duplicate Prepare requests.
	void showLanArchiveProgress(const std::string & hostFingerprint, std::size_t prepared,
		std::size_t total, std::size_t currentPercent);
	/// Restore the preview and enable retry after a failed or cancelled transfer.
	void resetLanArchiveProgress(const std::string & hostFingerprint, bool stopped, bool autoJoin);
};
