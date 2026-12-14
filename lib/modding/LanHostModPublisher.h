/*
 * LanHostModPublisher.h, part of VCMI engine
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 */
#pragma once

#include "LanModPackageStage.h"
#include "../filesystem/CZipSaver.h"
#include "../logging/CLogger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace LanHostModPublisher
{

/// Create a new share from an explicitly approved installed root. Existing shares are never replaced.
inline bool publishMissingRoot(const std::filesystem::path & userData, const TModID & rootId,
	const ModCompatibilityInfo & activeMods, const std::atomic<bool> & cancelled)
{
	namespace fs = std::filesystem;
	if(rootId.empty() || rootId == "core" || rootId == "vcmi"
		|| rootId.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != rootId.npos
		|| cancelled)
		return false;

	const auto mods = userData / "Mods";
	const auto root = mods / rootId;
	const auto shares = userData / "lan-mod-shares";
	const auto base = shares / (rootId + ".zip");
	const auto destination = ModVerificationInfo::hostArchivePathForRoot(activeMods, userData, rootId);
	const auto partial = shares / (".part-" + LanRelaunchToken::generate());
	bool ownsPartial = false;
	try
	{
		if(!fs::is_directory(fs::symlink_status(mods)) || !fs::is_directory(fs::symlink_status(root))
			|| !fs::is_regular_file(fs::symlink_status(root / "mod.json")))
			return false;

		struct File
		{
			fs::path path;
			std::string name;
			std::uintmax_t size;
		};
		std::vector<File> files;
		std::set<std::string> foldedNames;
		std::uintmax_t total = 0;
		const std::set<std::string> forbidden{".lod", ".snd", ".vid", ".exe", ".iso", ".cab"};
		const auto lower = [](std::string value)
		{
			std::transform(value.begin(), value.end(), value.begin(),
				[](unsigned char ch){ return static_cast<char>(std::tolower(ch)); });
			return value;
		};

		for(const auto & entry : fs::recursive_directory_iterator(root))
		{
			if(cancelled)
				return false;
			const auto status = entry.symlink_status();
			const auto name = rootId + "/" + entry.path().lexically_relative(root).generic_string();
			if(!LanModPackageStage::isSafeRelativePath(name) || !foldedNames.insert(lower(name)).second)
				throw std::runtime_error("Unsafe or duplicate mod package path");
			if(fs::is_directory(status))
				continue;
			if(!fs::is_regular_file(status) || forbidden.contains(lower(entry.path().extension().string())))
				throw std::runtime_error("Link, special file or potential original game data in mod");
			const auto size = entry.file_size();
			if(size > LanModPackageStage::maxEntryBytes || size > LanModPackageStage::maxUnpackedBytes - total
				|| files.size() >= LanModPackageStage::maxEntries)
				throw std::runtime_error("Mod exceeds LAN package limits");
			total += size;
			files.push_back({entry.path(), name, size});
		}
		std::sort(files.begin(), files.end(), [](const auto & a, const auto & b){ return a.name < b.name; });

		fs::create_directories(shares);
		if(!fs::is_directory(fs::symlink_status(shares)) || fs::exists(fs::symlink_status(destination)))
			return false;

		// Use a private, unique temporary path. A preview never sees an incomplete .zip.
		if(!AtomicModSettings::createNew(partial, ""))
			throw std::runtime_error("Cannot reserve LAN archive staging file");
		ownsPartial = true;
		{
			CZipSaver saver(std::make_shared<CDefaultIOApi>(), boost::filesystem::path(partial.native()));
			std::vector<char> buffer(64 * 1024);
			for(const auto & file : files)
			{
				if(cancelled || !fs::is_regular_file(fs::symlink_status(file.path)))
					throw std::runtime_error("LAN publication cancelled or source changed");
				std::ifstream input(file.path, std::ios::binary);
				if(!input)
					throw std::runtime_error("Cannot open mod file");
				auto output = saver.addFile(file.name);
				std::uintmax_t copied = 0;
				while(input)
				{
					if(cancelled)
						throw std::runtime_error("LAN publication cancelled");
					input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
					const auto count = input.gcount();
					if(count > 0)
					{
						if(static_cast<std::uintmax_t>(count) > file.size - copied
							|| output->write(reinterpret_cast<const ui8 *>(buffer.data()), count) != count)
							throw std::runtime_error("Mod file changed or ZIP write failed");
						copied += static_cast<std::uintmax_t>(count);
					}
				}
				if(input.bad() || copied != file.size)
					throw std::runtime_error("Mod file changed or read failed");
			}
		}
		if(cancelled || !LanModArchiveCache::isAllowedArchiveSize(partial))
			throw std::runtime_error("LAN publication cancelled or generated ZIP exceeds limits");
		{
			ZipArchive zip{boost::filesystem::path(partial.native())};
			std::map<std::string, std::uintmax_t> expected;
			for(const auto & file : files)
				expected.emplace(file.name, file.size);
			for(const auto & entry : zip.listEntries())
			{
				const auto found = expected.find(entry.name);
				if(found == expected.end() || found->second != entry.uncompressedSize)
					throw std::runtime_error("Generated ZIP does not match source entries");
				expected.erase(found);
			}
			if(!expected.empty())
				throw std::runtime_error("Generated ZIP is incomplete");
		}
		if(cancelled)
			throw std::runtime_error("LAN publication cancelled");
		// Only first native publication records ownership. A later source
		// version gets its own immutable file; explicit ZIPs are never replaced.
		std::optional<std::string> originDigest;
		if(destination == base)
		{
			originDigest = ModArchiveDigest::sha256File(partial, LanModArchiveCache::maxArchiveBytes);
			if(!originDigest)
				throw std::runtime_error("Cannot hash native LAN archive");
		}
		AtomicModSettings::publishWithoutReplacing(partial, destination);
		if(originDigest)
		{
			try
			{
				const auto marker = shares / (rootId + ".zip.native-origin");
				if(!AtomicModSettings::createNew(marker,
					ModVerificationInfo::fingerprintHostArchiveRoot(activeMods, rootId) + "\n" + *originDigest + "\n"))
					logGlobal->warn("LAN mod '%s': native origin could not be made durable", rootId);
			}
			catch(const std::exception & e)
			{
				// The published ZIP remains usable as an explicit share. Do not
				// claim that an untracked archive can be refreshed automatically.
				logGlobal->warn("LAN mod '%s': native origin not recorded: %s", rootId, e.what());
			}
		}
		std::error_code cleanup;
		fs::remove(partial, cleanup);
		logGlobal->info("LAN mod '%s': published approved installed root", rootId);
		return true;
	}
	catch(const std::exception & e)
	{
		if(ownsPartial)
		{
			std::error_code cleanup;
			fs::remove(partial, cleanup);
		}
		if(!cancelled)
			logGlobal->warn("LAN mod '%s': native publication failed: %s", rootId, e.what());
		return false;
	}
}

/// The same active gameplay roots used by the lobby manifest are intersected with explicit host consent.
inline std::set<TModID> publishApprovedMissingRoots(const ModCompatibilityInfo & activeMods,
	const std::set<TModID> & approved, const std::filesystem::path & userData, const std::atomic<bool> & cancelled)
{
	std::set<TModID> published;
	for(const auto & root : ModVerificationInfo::findNativeHostPublicationCandidates(activeMods, userData))
	{
		if(cancelled)
			break;
		if(approved.contains(root) && publishMissingRoot(userData, root, activeMods, cancelled))
			published.insert(root);
	}
	return published;
}
}
