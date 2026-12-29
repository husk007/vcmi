/*
 * LanModSession.cpp, part of VCMI engine
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 */
#include "StdInc.h"
#include "LanModSession.h"

#include "LanModPackageStage.h"
#include "ModManager.h"

#include "../VCMIDirs.h"

LanModSession::LanModSession(ModManager & modManager)
	: modManager(modManager)
{
}

ModSyncPlan LanModSession::planLanModSync(
	const ModListVerificationStatus & statuses, const ModArchiveHashes & expectedSha256) const
{
	const std::filesystem::path userDataPath(VCMIDirs::get().userDataPath().native());
	return ModVerificationInfo::buildSyncPlanFromPersistentCache(statuses, expectedSha256, userDataPath);
}

void LanModSession::beginLanSession()
{
	modManager.beginLanSession();
}

bool LanModSession::prepareInstalledOnlyLanSession(const ModCompatibilityInfo & hostMods, const LanRejoinTarget & target)
{
	const auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(hostMods);
	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
	if(!plan)
		throw std::runtime_error("Host requires missing or incompatible mod versions");
	if(!plan->requiresChanges())
		return false;

	modManager.prepareInstalledOnlyLanSession(*plan, target, hostMods);
	try
	{
		requestLanRelaunch();
	}
	catch(...)
	{
		restoreLanSession();
		throw;
	}
	return true;
}


bool LanModSession::prepareCachedLanSession(const ModCompatibilityInfo & hostMods,
	const ModArchiveManifest & archives, const LanRejoinTarget & target)
{
	auto statuses = ModVerificationInfo::verifyListAgainstLocalMods(hostMods);
	const auto installed = modManager.getAllMods();
	const std::filesystem::path userData(VCMIDirs::get().userDataPath().native());
	ModArchiveHashes staged;
	for(auto & [modId, status] : statuses)
	{
		if(status == ModVerificationStatus::VERSION_MISMATCH)
			return false; // Never mix staged content with an installed private version.
		if(status != ModVerificationStatus::NOT_INSTALLED)
			continue;
		const auto rootId = modId.substr(0, modId.find('.'));
		if(vstd::contains(installed, rootId))
			return false; // An installed root with a missing child is not replaceable.
		const auto offered = archives.find(rootId);
		if(offered == archives.end()
			|| !LanModPackageStage::stageVerifiedArchive(userData, rootId, offered->second.sha256))
			return false; // Must be in the verified cache and safe staging already.
		staged.emplace(rootId, offered->second.sha256);
		status = ModVerificationStatus::DISABLED;
	}
	if(staged.empty())
		return false;
	const auto plan = ModVerificationInfo::buildInstalledOnlyPlan(statuses);
	if(!plan || !plan->requiresChanges())
		return false;

	modManager.prepareLanSessionWithStagedMods(*plan, target, staged);
	try
	{
		requestLanRelaunch();
	}
	catch(...)
	{
		restoreLanSession();
		throw;
	}
	return true;
}

std::optional<LanRejoinTarget> LanModSession::consumeLanRejoinTarget()
{
	return modManager.consumeLanRejoinTarget();
}

bool LanModSession::restoreLanSession()
{
	lanRelaunchRequested.store(false, std::memory_order_release);
	const bool hadLanPreset = modManager.getActivePreset() == LanModSessionState::temporaryPresetName();
	modManager.restoreLanSession();
	return hadLanPreset;
}

void LanModSession::requestLanRelaunch()
{
	if(modManager.getActivePreset() != LanModSessionState::temporaryPresetName())
		throw std::runtime_error("Cannot relaunch without an active LAN mod preset");
	lanRelaunchRequested.store(true, std::memory_order_release);
}

bool LanModSession::consumeLanRelaunchRequest()
{
	return lanRelaunchRequested.exchange(false, std::memory_order_acq_rel);
}

void LanModSession::requestLanRestoreRelaunch()
{
	if(modManager.getActivePreset() == LanModSessionState::temporaryPresetName())
		throw std::runtime_error("Cannot restart personal mods before restoring the LAN preset");
	lanRestoreRelaunchRequested.store(true, std::memory_order_release);
}

bool LanModSession::consumeLanRestoreRelaunchRequest()
{
	return lanRestoreRelaunchRequested.exchange(false, std::memory_order_acq_rel);
}

std::string LanModSession::prepareControlledLanRelaunch()
{
	return modManager.prepareControlledRelaunch();
}

void LanModSession::restoreLanSessionOnShutdown()
{
	modManager.restoreLanSessionOnShutdown();
}
