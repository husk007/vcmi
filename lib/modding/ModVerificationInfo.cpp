/*
 * ModVerificationInfo.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "ModVerificationInfo.h"
#include "ModArchiveDigest.h"
#include "LanModArchiveCache.h"

#include <array>
#include <chrono>
#include <fstream>
#include <mutex>

#include "CModHandler.h"
#include "ModDescription.h"
#include "ModIncompatibility.h"
#include "ModScope.h"

#include "../json/JsonNode.h"
#include "../GameLibrary.h"

namespace
{
struct HostArchiveDigest
{
	std::uintmax_t size = 0;
	std::filesystem::file_time_type modified;
	std::string sha256;
};

/// Any peer may request the lobby preview, and each request lists every shared archive (up to 2 GiB each).
/// A digest is reused while size and modification time are unchanged, but only once the modification is older
/// than the timestamp granularity. LanHostArchiveTransfer hashes the pinned file again before serving bytes.
std::optional<std::string> hostArchiveDigest(const std::filesystem::path & archive)
{
	static std::mutex cacheMutex;
	static std::map<std::filesystem::path, HostArchiveDigest> cache;

	std::error_code error;
	const auto size = std::filesystem::file_size(archive, error);
	if(error)
		return std::nullopt;
	const auto modified = std::filesystem::last_write_time(archive, error);
	if(error)
		return std::nullopt;
	const bool settled = std::filesystem::file_time_type::clock::now() - modified > std::chrono::seconds(2);

	if(settled)
	{
		std::lock_guard lock(cacheMutex);
		const auto found = cache.find(archive);
		if(found != cache.end() && found->second.size == size && found->second.modified == modified)
			return found->second.sha256;
	}

	auto digest = ModArchiveDigest::sha256File(archive, LanModArchiveCache::maxArchiveBytes);
	if(digest && settled)
	{
		std::lock_guard lock(cacheMutex);
		cache[archive] = HostArchiveDigest{size, modified, *digest};
	}
	return digest;
}
}

JsonNode ModVerificationInfo::jsonSerializeList(const ModCompatibilityInfo & input)
{
	JsonNode output;

	for(const auto & mod : input)
	{
		JsonNode modWriter;
		modWriter["modId"].String() = mod.first;
		modWriter["name"].String() = mod.second.name;
		if (!mod.second.parent.empty())
			modWriter["parent"].String() = mod.second.parent;
		modWriter["version"].String() = mod.second.version.toString();
		output.Vector().push_back(modWriter);
	}

	return output;
}

ModCompatibilityInfo ModVerificationInfo::jsonDeserializeList(const JsonNode & input)
{
	ModCompatibilityInfo output;

	for(const auto & mod : input.Vector())
	{
		ModVerificationInfo info;
		info.version = CModVersion::fromString(mod["version"].String());
		info.name = mod["name"].String();
		info.parent = mod["parent"].String();
		info.checksum = 0;
		info.impactsGameplay = true;

		if(!mod["modId"].isNull())
			output[mod["modId"].String()] = info;
		else
			output[mod["name"].String()] = info;
	}

	return output;
}

std::string ModVerificationInfo::fingerprintHostMods(const ModCompatibilityInfo & input)
{
	std::string representation;
	const auto append = [&representation](const std::string & field)
	{
		representation += std::to_string(field.size()) + ":" + field;
	};
	for(const auto & [modId, mod] : input)
	{
		append(modId);
		append(mod.version.toString());
		append(mod.parent);
		append(std::to_string(mod.checksum));
		append(mod.impactsGameplay ? "1" : "0");
	}
	ModArchiveDigest::Sha256 digest;
	digest.update(representation.data(), representation.size());
	return digest.finish();
}

std::string ModVerificationInfo::fingerprintLanHostOffer(const ModCompatibilityInfo & mods, const ModArchiveManifest & archives)
{
	// The host may change a shared archive while the guest restarts. A mod-list
	// fingerprint alone would approve the new package without a fresh consent.
	std::string representation = "lan-mod-sync-host-offer-v1";
	const auto append = [&representation](const std::string & field)
	{
		representation += std::to_string(field.size()) + ":" + field;
	};
	append(fingerprintHostMods(mods));
	for(const auto & [rootId, archive] : archives)
	{
		append(rootId);
		append(archive.sha256);
		append(std::to_string(archive.bytes));
	}
	ModArchiveDigest::Sha256 digest;
	digest.update(representation.data(), representation.size());
	return digest.finish();
}

ModListVerificationStatus ModVerificationInfo::verifyListAgainstLocalMods(const ModCompatibilityInfo & modList)
{
	ModListVerificationStatus result;

	for(const auto & m : LIBRARY->modh->getActiveMods())
	{
		if(modList.count(m))
			continue;

		// FIXME: for some reason parent mod (e.g. hota) is not present in save mod list even if its submods are
		// workaround for this and exclude such mods from comparison list if submods are found
		bool hasSubmod = false;
		for (const auto & mod : modList)
			hasSubmod = hasSubmod || boost::starts_with(mod.first, m + '.');

		if (hasSubmod)
			continue;

		if (m == ModScope::scopeBuiltin())
			continue;

		if(LIBRARY->modh->getModInfo(m).affectsGameplay())
			result[m] = ModVerificationStatus::EXCESSIVE;
	}

	for(const auto & infoPair : modList)
	{
		auto & remoteModId = infoPair.first;
		auto & remoteModInfo = infoPair.second;

		if (remoteModId == ModScope::scopeBuiltin())
			continue;

		bool modAffectsGameplay = remoteModInfo.impactsGameplay;
		//parent mod affects gameplay if child affects too
		for(const auto & subInfoPair : modList)
			modAffectsGameplay |= (subInfoPair.second.impactsGameplay && subInfoPair.second.parent == remoteModId);

		if(!vstd::contains(LIBRARY->modh->getAllMods(), remoteModId))
		{
			result[remoteModId] = ModVerificationStatus::NOT_INSTALLED;
			continue;
		}

		const auto & localVersion = LIBRARY->modh->getModInfo(remoteModId).getVersion();
		modAffectsGameplay |= LIBRARY->modh->getModInfo(remoteModId).affectsGameplay();

		// skip it. Such mods should only be present in old saves or if mod changed and no longer affects gameplay
		if (!modAffectsGameplay)
			continue;

		if(remoteModInfo.version != localVersion)
		{
			result[remoteModId] = ModVerificationStatus::VERSION_MISMATCH;
			continue;
		}

		if (!vstd::contains(LIBRARY->modh->getActiveMods(), remoteModId))
		{
			result[remoteModId] = ModVerificationStatus::DISABLED;
			continue;
		}

		result[remoteModId] = ModVerificationStatus::FULL_MATCH;
	}

	return result;
}

bool ModSyncPlan::requiresChanges() const
{
	return !downloadOrUpdate.empty() || !reuseCachedArchive.empty() || !activate.empty() || !deactivate.empty();
}

bool ModSyncPlan::matchesResolvedHostMods(const ModCompatibilityInfo & hostMods, const std::vector<TModID> & resolvedMods) const
{
	const std::set<TModID> active(resolvedMods.begin(), resolvedMods.end());
	for(const auto & [modId, info] : hostMods)
		if(info.impactsGameplay && !active.contains(modId))
			return false;
	for(const auto & modId : activate)
		if(!active.contains(modId))
			return false;
	for(const auto & modId : deactivate)
		if(active.contains(modId))
			return false;
	return true;
}

static bool isReservedWindowsLanComponent(std::string component)
{
	std::transform(component.begin(), component.end(), component.begin(), [](unsigned char ch){
		return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
	});

	if(component == "con" || component == "prn" || component == "aux" || component == "nul"
		|| component == "conin$" || component == "conout$" || component == "clock$")
		return true;

	return component.size() == 4 && (component.compare(0, 3, "com") == 0 || component.compare(0, 3, "lpt") == 0)
		&& component[3] >= '1' && component[3] <= '9';
}

static bool isValidLanModId(const TModID & modId)
{
	if(modId.empty() || modId.front() == '.' || modId.back() == '.'
		|| modId.find("..") != TModID::npos
		|| modId.find_first_of("<>:\"/\\|?*") != TModID::npos)
		return false;

	if(std::any_of(modId.begin(), modId.end(), [](unsigned char ch){
		return ch < 0x20 || ch == 0x7f || (ch >= 'A' && ch <= 'Z');
	}))
		return false;

	// Every component becomes a directory name when installing nested mods.
	for(size_t begin = 0; begin < modId.size();)
	{
		const size_t end = modId.find('.', begin);
		const std::string component = modId.substr(begin, end - begin);
		if(component.back() == ' ' || isReservedWindowsLanComponent(component))
			return false;
		if(end == TModID::npos)
			break;
		begin = end + 1;
	}
	return true;
}

void ModVerificationInfo::addLatentLanSubmodMismatches(ModListVerificationStatus & statuses,
	const ModCompatibilityInfo & hostMods, const std::vector<TModID> & enabledGameplaySubmods)
{
	std::set<TModID> activatedRoots;
	for(const auto & [modId, status] : statuses)
		if(status == ModVerificationStatus::DISABLED && isValidLanModId(modId))
			activatedRoots.insert(modId.substr(0, modId.find('.')));

	for(const auto & modId : enabledGameplaySubmods)
	{
		const auto dot = modId.find('.');
		if(dot == modId.npos || !isValidLanModId(modId) || !activatedRoots.contains(modId.substr(0, dot)))
			continue;
		if(hostMods.contains(modId))
			continue;
		// A required nested submod also needs every ancestor enabled.
		const auto prefix = modId + '.';
		if(std::any_of(hostMods.begin(), hostMods.end(),
			[&prefix](const auto & entry){ return boost::starts_with(entry.first, prefix); }))
			continue;
		statuses.emplace(modId, ModVerificationStatus::EXCESSIVE);
	}
}

static std::set<TModID> hostArchiveRoots(const ModCompatibilityInfo & activeMods, bool gameplayOnly)
{
	// An active gameplay submod can require a root whose own definition is cosmetic.
	std::set<TModID> activeRoots;
	for(const auto & [modId, info] : activeMods)
	{
		if((gameplayOnly && !info.impactsGameplay) || !isValidLanModId(modId))
			continue;
		const TModID rootId = modId.substr(0, modId.find('.'));
		if(rootId != ModScope::scopeBuiltin())
			activeRoots.insert(rootId);
	}
	return activeRoots;
}

static bool isHostShareDirectory(const std::filesystem::path & directory)
{
	std::error_code error;
	return std::filesystem::is_directory(std::filesystem::symlink_status(directory, error)) && !error;
}

std::string ModVerificationInfo::fingerprintHostArchiveRoot(const ModCompatibilityInfo & activeMods, const TModID & rootId)
{
	ModCompatibilityInfo selected;
	for(const auto & [modId, info] : activeMods)
		if(modId == rootId || modId.starts_with(rootId + "."))
			selected.emplace(modId, info);
	return fingerprintHostMods(selected);
}

std::filesystem::path ModVerificationInfo::hostArchivePathForRoot(const ModCompatibilityInfo & activeMods,
	const std::filesystem::path & userDataPath, const TModID & rootId)
{
	namespace fs = std::filesystem;
	if(!isValidLanModId(rootId) || rootId.find('.') != rootId.npos)
		return {};
	const auto shares = userDataPath / "lan-mod-shares";
	const auto base = shares / (rootId + ".zip");
	if(!isHostShareDirectory(shares) || !LanModArchiveCache::isAllowedArchiveSize(base))
		return base;

	// An untracked ZIP is an explicit host share. Never replace or silently
	// supersede it. A native origin binds both the original metadata and bytes.
	const auto marker = shares / (rootId + ".zip.native-origin");
	std::error_code error;
	if(!fs::is_regular_file(fs::symlink_status(marker, error)) || error)
		return base;
	std::array<char, 130> record{};
	std::ifstream input(marker, std::ios::binary);
	if(!input.read(record.data(), record.size()) || input.peek() != std::char_traits<char>::eof()
		|| record[64] != '\n' || record[129] != '\n')
		return base;
	const std::string initialFingerprint(record.data(), 64);
	const std::string initialDigest(record.data() + 65, 64);
	if(!ModArchiveDigest::isSha256(initialFingerprint) || !ModArchiveDigest::isSha256(initialDigest))
		return base;
	const auto actualDigest = hostArchiveDigest(base);
	if(!actualDigest || !ModArchiveDigest::sameSha256(initialDigest, *actualDigest))
		return base; // The owner replaced the explicit share after publication.

	const auto currentFingerprint = fingerprintHostArchiveRoot(activeMods, rootId);
	if(currentFingerprint == initialFingerprint)
		return base;
	// Keep the initial native ZIP and every previous variant untouched. Until
	// the new publication is ready, the old bytes must not be offered as current.
	return shares / (rootId + "." + currentFingerprint + ".zip");
}

std::set<TModID> ModVerificationInfo::findUnpublishedHostGameplayRoots(
	const ModCompatibilityInfo & activeMods, const std::filesystem::path & userDataPath)
{
	auto missing = hostArchiveRoots(activeMods, true);
	const auto shareDirectory = userDataPath / "lan-mod-shares";
	if(isHostShareDirectory(shareDirectory))
		std::erase_if(missing, [&](const auto & rootId)
		{
			return LanModArchiveCache::isAllowedArchiveSize(hostArchivePathForRoot(activeMods, userDataPath, rootId));
		});
	return missing;
}

std::set<TModID> ModVerificationInfo::findNativeHostPublicationCandidates(
	const ModCompatibilityInfo & activeMods, const std::filesystem::path & userDataPath)
{
	namespace fs = std::filesystem;
	const auto mods = userDataPath / "Mods";
	const auto shares = userDataPath / "lan-mod-shares";
	if(!isHostShareDirectory(mods))
		return {};
	std::error_code error;
	const auto sharesStatus = fs::symlink_status(shares, error);
	if(!fs::is_directory(sharesStatus) && sharesStatus.type() != fs::file_type::not_found)
		return {};

	auto missing = findUnpublishedHostGameplayRoots(activeMods, userDataPath);
	std::erase_if(missing, [&](const auto & rootId)
	{
		if(rootId.empty() || rootId == "core" || rootId == "vcmi"
			|| rootId.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != rootId.npos)
			return true;
		const auto root = mods / rootId;
		std::error_code ec;
		if(!isHostShareDirectory(root) || !fs::is_regular_file(fs::symlink_status(root / "mod.json", ec)) || ec)
			return true;
		return fs::symlink_status(hostArchivePathForRoot(activeMods, userDataPath, rootId), ec).type() != fs::file_type::not_found;
	});
	return missing;
}

ModArchiveManifest ModVerificationInfo::buildHostArchiveManifest(
	const ModCompatibilityInfo & activeMods, const std::filesystem::path & userDataPath)
{
	ModArchiveManifest manifest;
	const auto shareDirectory = userDataPath / "lan-mod-shares";
	if(!isHostShareDirectory(shareDirectory))
		return manifest;
	std::error_code error;

	for(const auto & rootId : hostArchiveRoots(activeMods, false))
	{
		if(manifest.size() >= 64)
			break;

		const auto archive = hostArchivePathForRoot(activeMods, userDataPath, rootId);
		if(!LanModArchiveCache::isAllowedArchiveSize(archive))
			continue;
		const auto digest = hostArchiveDigest(archive);
		if(!digest)
			continue;
		const auto size = std::filesystem::file_size(archive, error);
		if(error)
			continue;
		manifest.emplace(rootId, ModArchiveManifestEntry{*digest, static_cast<std::int64_t>(size)});
	}
	return manifest;
}

LanArchivePreview ModVerificationInfo::inspectHostArchiveAvailability(
	const ModListVerificationStatus & statuses, const ModArchiveManifest & hostArchives,
	const std::filesystem::path & userDataPath)
{
	LanArchivePreview availability;
	for(const auto & [modId, status] : statuses)
	{
		if((status != ModVerificationStatus::NOT_INSTALLED && status != ModVerificationStatus::VERSION_MISMATCH)
			|| !isValidLanModId(modId))
			continue;
		const auto rootId = modId.substr(0, modId.find('.'));
		availability.emplace(rootId, LanArchivePreviewState::UNAVAILABLE);
	}

	for(auto & [rootId, state] : availability)
	{
		const auto offered = hostArchives.find(rootId);
		if(offered == hostArchives.end() || !ModArchiveDigest::isSha256(offered->second.sha256)
			|| offered->second.bytes <= 0
			|| static_cast<std::uintmax_t>(offered->second.bytes) > LanModArchiveCache::maxArchiveBytes)
			continue;

		state = LanArchivePreviewState::OFFERED_BY_HOST;
		if(LanModArchiveCache::findVerifiedArchive(userDataPath, rootId, offered->second.sha256))
			state = LanArchivePreviewState::VERIFIED_IN_CACHE;
	}
	return availability;
}

bool ModVerificationInfo::hasPrivateLanModConflict(const TModID & modId, ModVerificationStatus status,
	const std::vector<TModID> & installedMods)
{
	if(status == ModVerificationStatus::VERSION_MISMATCH)
		return true;
	if(status != ModVerificationStatus::NOT_INSTALLED || !isValidLanModId(modId))
		return false;
	const auto rootId = modId.substr(0, modId.find('.'));
	return std::find(installedMods.begin(), installedMods.end(), rootId) != installedMods.end();
}

bool ModVerificationInfo::canPrepareMissingHostArchives(const ModListVerificationStatus & statuses,
	const LanArchivePreview & availability, const std::vector<TModID> & installedMods)
{
	bool needsAnArchive = false;
	for(const auto & [modId, status] : statuses)
	{
		// Private installed versions must not be overlaid by host archive contents.
		if(hasPrivateLanModConflict(modId, status, installedMods))
			return false;
		if(status != ModVerificationStatus::NOT_INSTALLED)
			continue;
		if(!isValidLanModId(modId))
			return false;
		needsAnArchive = true;
		const auto rootId = modId.substr(0, modId.find('.'));
		const auto found = availability.find(rootId);
		if(found == availability.end() || found->second == LanArchivePreviewState::UNAVAILABLE)
			return false;
	}
	return needsAnArchive;
}

LanModPreviewAction ModVerificationInfo::getLanPreviewAction(
	ModVerificationStatus status, LanArchivePreviewState archiveState, bool completeUsableHostOffer, bool installedOnlyPreparationAvailable,
	bool privateRootConflict)
{
	switch(status)
	{
		case ModVerificationStatus::FULL_MATCH:
			return LanModPreviewAction::NONE;
		case ModVerificationStatus::DISABLED:
			return installedOnlyPreparationAvailable || completeUsableHostOffer ? LanModPreviewAction::ENABLE : LanModPreviewAction::MANUAL;
		case ModVerificationStatus::EXCESSIVE:
			return installedOnlyPreparationAvailable || completeUsableHostOffer ? LanModPreviewAction::DISABLE : LanModPreviewAction::MANUAL;
		case ModVerificationStatus::VERSION_MISMATCH:
			return LanModPreviewAction::PRIVATE_CONFLICT; // Never overlay a private installed version.
		case ModVerificationStatus::NOT_INSTALLED:
			if(privateRootConflict)
				return LanModPreviewAction::PRIVATE_CONFLICT;
			if(!completeUsableHostOffer)
				return LanModPreviewAction::MANUAL;
			if(archiveState == LanArchivePreviewState::VERIFIED_IN_CACHE)
				return LanModPreviewAction::USE_CACHE;
			if(archiveState == LanArchivePreviewState::OFFERED_BY_HOST)
				return LanModPreviewAction::DOWNLOAD;
			return LanModPreviewAction::MANUAL;
	}
	return LanModPreviewAction::MANUAL;
}

std::uint64_t ModVerificationInfo::estimateUncachedArchiveBytes(
	const LanArchivePreview & availability, const ModArchiveManifest & hostArchives)
{
	std::uint64_t total = 0;
	for(const auto & [rootId, state] : availability)
	{
		if(state != LanArchivePreviewState::OFFERED_BY_HOST)
			continue;
		const auto found = hostArchives.find(rootId);
		if(found != hostArchives.end() && found->second.bytes > 0)
			total += static_cast<std::uint64_t>(found->second.bytes);
	}
	return total;
}

std::vector<std::string> ModVerificationInfo::describeLanArchiveConsent(
	const ModCompatibilityInfo & hostMods, const LanArchivePreview & availability,
	const ModArchiveManifest & hostArchives)
{
	std::vector<std::string> descriptions;
	for(const auto & [rootId, state] : availability)
	{
		if(state == LanArchivePreviewState::UNAVAILABLE)
			continue;
		const auto offered = hostArchives.find(rootId);
		if(offered == hostArchives.end())
			continue;

		std::string description = rootId;
		for(const auto & [modId, info] : hostMods)
		{
			if(modId == rootId)
				description += " (" + info.version.toString() + ")";
			else if(modId.size() > rootId.size() && modId.compare(0, rootId.size(), rootId) == 0
				&& modId[rootId.size()] == '.')
				description += " / " + modId + " (" + info.version.toString() + ")";
		}
		description += " [SHA-256 " + offered->second.sha256.substr(0, 12) + "]";
		descriptions.push_back(std::move(description));
	}
	return descriptions;
}

std::optional<ModSyncPlan> ModVerificationInfo::buildInstalledOnlyPlan(const ModListVerificationStatus & statuses)
{
	ModSyncPlan plan;
	for(const auto & [modId, status] : statuses)
	{
		if(!isValidLanModId(modId))
			return std::nullopt;
		if(modId == ModScope::scopeBuiltin())
			continue;

		switch(status)
		{
			case ModVerificationStatus::FULL_MATCH:
				break;
			case ModVerificationStatus::DISABLED:
				plan.activate.insert(modId);
				break;
			case ModVerificationStatus::EXCESSIVE:
				plan.deactivate.insert(modId);
				break;
			case ModVerificationStatus::NOT_INSTALLED:
			case ModVerificationStatus::VERSION_MISMATCH:
				return std::nullopt;
			default:
				return std::nullopt;
		}
	}
	return plan;
}

bool ModVerificationInfo::matchesLanJoinPreparation(const ModListVerificationStatus & statuses, LanJoinPreparation preparation)
{
	const auto plan = buildInstalledOnlyPlan(statuses);
	switch(preparation)
	{
		case LanJoinPreparation::DIRECT:
			return plan && std::all_of(statuses.begin(), statuses.end(), [](const auto & entry)
			{
				return entry.second == ModVerificationStatus::FULL_MATCH;
			});
		case LanJoinPreparation::INSTALLED_ONLY:
			return plan && plan->requiresChanges();
		case LanJoinPreparation::CACHED_ARCHIVES:
			return !plan;
	}
	return false;
}

ModSyncPlan ModVerificationInfo::buildSyncPlan(
	const ModListVerificationStatus & statuses,
	const ModArchiveHashes & expectedSha256,
	const ModArchiveHashes & verifiedCachedSha256)
{
	ModSyncPlan plan;

	for(const auto & [modId, status] : statuses)
	{
		if(!isValidLanModId(modId))
			throw std::runtime_error("LAN mod compatibility list contains unsafe mod ID");
		if(modId == ModScope::scopeBuiltin())
			continue;

		const TModID rootId = modId.substr(0, modId.find('.'));

		switch(status)
		{
			case ModVerificationStatus::NOT_INSTALLED:
			case ModVerificationStatus::VERSION_MISMATCH:
			{
				const auto expected = expectedSha256.find(rootId);
				if(expected == expectedSha256.end() || !ModArchiveDigest::isSha256(expected->second))
					throw std::runtime_error("LAN mod archive is missing a valid SHA-256: " + rootId);
				const auto cached = verifiedCachedSha256.find(rootId);
				if(cached != verifiedCachedSha256.end()
					&& ModArchiveDigest::sameSha256(expected->second, cached->second))
					plan.reuseCachedArchive.insert(rootId);
				else
					plan.downloadOrUpdate.insert(rootId);

				plan.activate.insert(rootId);
				plan.activate.insert(modId);
				break;
			}
			case ModVerificationStatus::DISABLED:
				plan.activate.insert(rootId);
				plan.activate.insert(modId);
				break;
			case ModVerificationStatus::EXCESSIVE:
				plan.deactivate.insert(modId);
				break;
			case ModVerificationStatus::FULL_MATCH:
				break;
			default:
				throw std::runtime_error("LAN mod compatibility list contains unknown mod status");
		}
	}

	for(const auto & rootId : plan.downloadOrUpdate)
		plan.reuseCachedArchive.erase(rootId);

	// Nested submods also require their intermediate parents. A matching submod
	// protects its parents from an inconsistent excessive-mod status.
	for(const auto & [modId, status] : statuses)
	{
		if(modId == ModScope::scopeBuiltin() || status == ModVerificationStatus::EXCESSIVE)
			continue;

		for(size_t separator = modId.find('.'); separator != std::string::npos; separator = modId.find('.', separator + 1))
		{
			const TModID ancestor = modId.substr(0, separator);
			if(status != ModVerificationStatus::FULL_MATCH)
				plan.activate.insert(ancestor);
			plan.deactivate.erase(ancestor);
		}
	}

	// Required mods and submods must not be deactivated by contradictory statuses.
	for(const auto & modId : plan.activate)
		plan.deactivate.erase(modId);

	return plan;
}

ModSyncPlan ModVerificationInfo::buildSyncPlanFromPersistentCache(
	const ModListVerificationStatus & statuses,
	const ModArchiveHashes & expectedSha256,
	const std::filesystem::path & userDataPath)
{
	// Validate the manifest and identify missing packages before accessing disk.
	const auto missing = buildSyncPlan(statuses, expectedSha256, {});
	if(missing.downloadOrUpdate.empty())
		return missing;

	ModArchiveHashes neededDigests;
	for(const auto & rootId : missing.downloadOrUpdate)
		neededDigests.emplace(rootId, expectedSha256.at(rootId));

	return buildSyncPlan(statuses, expectedSha256,
		LanModArchiveCache::verifiedArchiveDigests(userDataPath, neededDigests));
}
