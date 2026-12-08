/*
 * ModManager.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../json/JsonNode.h"
#include "../filesystem/ResourcePath.h"
#include "LanRejoinTarget.h"
#include "ModVerificationInfo.h"

#include <filesystem>

class JsonNode;
class ModDescription;
struct CModVersion;

using TModID = std::string;
using TModList = std::vector<TModID>;
using TModSet = std::set<TModID>;

/// Provides interface to access list of locally installed mods
class ModsState : boost::noncopyable
{
	TModList modList;

public:
	ModsState();

	TModList getInstalledMods() const;
	double getInstalledModSizeMegabytes(const TModID & modName) const;
};

enum class LanSessionStartupAction
{
	NONE,
	RESTORED,
	RESUMED
};

/// Keeps the player's original mod preset intact during temporary LAN sessions.
struct ModSyncPlan;

class DLL_LINKAGE LanModSessionState
{
public:
	static const std::string & temporaryPresetName();
	/// Restore validated original settings when the primary JSON is damaged.
	static JsonNode restoreDamagedSettings(const std::filesystem::path & settings);
	/// Use the complete independent snapshot when it belongs to the current LAN session.
	static bool restoreCompleteBackupIfPresent(JsonNode & restored, const JsonNode & sessionConfig,
		const std::filesystem::path & settings);
	static void begin(JsonNode & config);
	/// Apply an installed-only host diff exclusively to the temporary LAN preset.
	static void applyInstalledOnlyPlan(JsonNode & config, const ModSyncPlan & plan);
	/// Apply the host selection without inheriting submod flags for newly mounted roots.
	static void applyStagedPlan(JsonNode & config, const ModSyncPlan & plan, const ModArchiveHashes & staged);
	/// Unselected gameplay submods must not be automatically enabled during LAN preparation.
	static bool allowAutomaticSubmod(const JsonNode & config, const TModID & rootId, bool affectsGameplay, bool compatibilityPatch);
	/// Store and recover the exact host selected by the player for a controlled relaunch.
	static void setRejoinTarget(JsonNode & config, const LanRejoinTarget & target);
	/// Persist explicitly approved, verified LAN roots only in the temporary session.
	static void setStagedMods(JsonNode & config, const ModArchiveHashes & staged);
	/// Only the matching one-shot relaunch token may expose staged roots to discovery.
	static ModArchiveHashes stagedModsForControlledRelaunch(const JsonNode & config, const std::string & token);
	static std::optional<LanRejoinTarget> getRejoinTarget(const JsonNode & config);
	/// Refuse personal preset operations while the LAN recovery snapshot is active.
	static void requirePersonalPresetUnlocked(const JsonNode & config);
	static void prepareControlledRelaunch(JsonNode & config, const std::string & relaunchToken);
	static LanSessionStartupAction recoverOnStartup(JsonNode & config, const std::string & relaunchToken);
	static bool restore(JsonNode & config);
	/// Skip shutdown rollback only while a controlled client relaunch is pending.
	static bool shouldRestoreOnShutdown(const JsonNode & config);
};

/// Provides interface to access or change current mod preset
class ModsPresetState : boost::noncopyable
{
	JsonNode modConfig;
	JsonPath settingsPath; // which mod-settings file we read AND write
	std::optional<LanRejoinTarget> pendingLanRejoinTarget;

	bool saveConfigurationState(const JsonNode & state) const;
	void createInitialPreset();
	void importInitialPreset();

	const JsonNode & getActivePresetConfig() const;

public:
	explicit ModsPresetState(bool useTestPreset = false, const std::string & relaunchToken = {});

	void createNewPreset(const std::string & presetName);
	void deletePreset(const std::string & presetName);
	void activatePreset(const std::string & presetName);
	void beginLanSession();
	void prepareInstalledOnlyLanSession(const ModSyncPlan & plan, const LanRejoinTarget & target);
	void prepareLanSessionWithStagedMods(const ModSyncPlan & plan, const LanRejoinTarget & target, const ModArchiveHashes & staged);
	std::optional<LanRejoinTarget> consumeLanRejoinTarget();
	void prepareControlledRelaunch(const std::string & relaunchToken);
	void restoreLanSession();
	void restoreLanSessionOnShutdown();
	void renamePreset(const std::string & oldPresetName, const std::string & newPresetName);

	std::vector<std::string> getAllPresets() const;
	std::string getActivePreset() const;

	JsonNode exportCurrentPreset() const;

	/// Imports preset from provided json
	/// Returns name of imported preset on success
	std::string importPreset(const JsonNode & data);

	void setModActive(const TModID & modName, bool isActive);

	void addRootMod(const TModID & modName);
	void eraseRootMod(const TModID & modName);
	void removeOldMods(const TModList & modsToKeep);

	bool allowAutomaticSubmod(const TModID & rootId, bool affectsGameplay, bool compatibilityPatch) const;
	void setSettingActive(const TModID & modName, const TModID & settingName, bool isActive);
	void eraseModSetting(const TModID & modName, const TModID & settingName);

	/// Returns list of all mods active in current preset. Mod order is unspecified
	TModList getActiveMods() const;
	/// Apply the same LAN preset changes to a copy, without writing settings.
	TModList previewInstalledOnlyLanMods(const ModSyncPlan & plan) const;

	/// Returns list of currently active root mods (non-submod)
	TModList getActiveRootMods() const;
	/// Returns list of root mods present in specified preset
	TModList getRootMods(const std::string & presetName) const;

	/// Returns list of all known settings (submods) for a specified mod
	std::map<TModID, bool> getModSettings(const TModID & modID) const;
	std::optional<uint32_t> getValidatedChecksum(const TModID & modName) const;
	void setValidatedChecksum(const TModID & modName, std::optional<uint32_t> value);

	void saveConfigurationState() const;
};

/// Provides access to mod properties
class ModsStorage : boost::noncopyable
{
	std::map<TModID, ModDescription> mods;

public:
	ModsStorage(const TModList & modsToLoad, const JsonNode & repositoryList);

	const ModDescription & getMod(const TModID & fullID) const;

	TModList getAllMods() const;
};

class ModDependenciesResolver : boost::noncopyable
{
	/// all currently active mods, in their load order
	TModList activeMods;

	/// Mods from current preset that failed to load due to invalid dependencies
	TModList brokenMods;

public:
	ModDependenciesResolver(const TModList & modsToResolve, const ModsStorage & storage);

	void tryAddMods(TModList modsToResolve, const ModsStorage & storage);

	const TModList & getActiveMods() const;
	const TModList & getBrokenMods() const;
};

/// Provides public interface to access mod state
class DLL_LINKAGE ModManager : boost::noncopyable
{
	std::unique_ptr<ModsState> modsState;
	std::unique_ptr<ModsPresetState> modsPreset;
	std::unique_ptr<ModsStorage> modsStorage;
	std::unique_ptr<ModDependenciesResolver> depedencyResolver;

	void generateLoadOrder(TModList desiredModList);
	void eraseMissingModsFromPreset();
	void addNewModsToPreset();
	void syncDemoModState();
	void updatePreset(const ModDependenciesResolver & newData);

	TModList getInstalledValidMods() const;
	TModList collectDependenciesRecursive(const TModID & modID) const;

	void tryEnableMod(const TModID & modList);

public:
	/// newMods - installed mods to activate together with mods from active preset
	ModManager(const JsonNode & repositoryList, bool useTestPreset = false, const TModList & newMods = {}, const std::string & relaunchToken = {});
	ModManager();
	~ModManager();

	const ModDescription & getModDescription(const TModID & modID) const;
	const TModList & getActiveMods() const;
	TModList getAllMods() const;

	bool isModSettingActive(const TModID & rootModID, const TModID & modSettingID) const;
	std::map<TModID, bool> getModSettings(const TModID & rootModID) const;
	bool isModActive(const TModID & modID) const;
	std::optional<uint32_t> getValidatedChecksum(const TModID & modName) const;
	void setValidatedChecksum(const TModID & modName, std::optional<uint32_t> value);
	void saveConfigurationState() const;
	double getInstalledModSizeMegabytes(const TModID & modName) const;

	void tryEnableMods(const TModList & modList);
	void tryDisableMod(const TModID & modName);

	void createNewPreset(const std::string & presetName);
	void deletePreset(const std::string & presetName);
	void activatePreset(const std::string & presetName);
	void beginLanSession();
	bool canPrepareInstalledOnlyLanSession(const ModSyncPlan & plan, const ModCompatibilityInfo & hostMods) const;
	void prepareInstalledOnlyLanSession(const ModSyncPlan & plan, const LanRejoinTarget & target, const ModCompatibilityInfo & hostMods);
	void prepareLanSessionWithStagedMods(const ModSyncPlan & plan, const LanRejoinTarget & target, const ModArchiveHashes & staged);
	std::optional<LanRejoinTarget> consumeLanRejoinTarget();
	/// Persist a new one-shot token before spawning a replacement client.
	std::string prepareControlledRelaunch();
	void prepareControlledRelaunch(const std::string & relaunchToken);
	void restoreLanSession();
	void restoreLanSessionOnShutdown();
	void renamePreset(const std::string & oldPresetName, const std::string & newPresetName);

	std::vector<std::string> getAllPresets() const;
	std::string getActivePreset() const;

	JsonNode exportCurrentPreset() const;

	/// Imports preset from provided json
	/// Returns name of imported preset and list of mods that must be installed to activate preset
	std::tuple<std::string, TModList> importPreset(const JsonNode & data);
};
