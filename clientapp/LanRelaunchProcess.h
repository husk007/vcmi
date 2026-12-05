/*
 * LanRelaunchProcess.h, part of VCMI engine
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 */
#pragma once

#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "../lib/modding/LanRelaunchTokenFormat.h"
#include "../lib/modding/LanRelaunchSupport.h"

#if defined(VCMI_ANDROID)
#include "../lib/CAndroidVMHelper.h"
#endif

#if !defined(VCMI_MOBILE)
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <spawn.h>
#include <unistd.h>
#ifdef __APPLE__
extern char ** environ; // macOS headers do not declare it
#endif
#endif
#endif

/// Starts a new VCMI client process with a previously persisted one-shot session marker.
namespace LanRelaunchProcess
{
inline bool isValidToken(const std::string & token)
{
	return LanRelaunchTokenFormat::isValid(token);
}

#if defined(VCMI_ANDROID)
/// Android cannot spawn a second client process. NativeMethods.relaunchGame starts a helper
/// activity that ends this process and opens the game again with the token as argument.
inline std::uint64_t spawnImpl(const std::filesystem::path &, const std::string * token, bool)
{
	if(token && !isValidToken(*token))
		throw std::invalid_argument("LAN relaunch token must contain 64 lowercase hexadecimal characters");
	CAndroidVMHelper helper;
	helper.callCustomMethod(CAndroidVMHelper::NATIVE_METHODS_DEFAULT_CLASS, "relaunchGame", "(Ljava/lang/String;)V",
		[&token](JNIEnv * env, jclass cls, jmethodID method)
		{
			if(!method)
			{
				if(env->ExceptionCheck())
					env->ExceptionClear();
				throw std::runtime_error("NativeMethods.relaunchGame is not available");
			}
			jstring argument = env->NewStringUTF(token ? token->c_str() : "");
			if(!argument)
			{
				if(env->ExceptionCheck())
					env->ExceptionClear();
				throw std::runtime_error("Unable to allocate LAN relaunch argument");
			}
			env->CallStaticVoidMethod(cls, method, argument);
			env->DeleteLocalRef(argument);
			if(env->ExceptionCheck())
			{
				env->ExceptionClear();
				throw std::runtime_error("NativeMethods.relaunchGame failed");
			}
		});
	return 0;
}
#elif !defined(VCMI_MOBILE)
/// When the running binary is inside a temporary AppImage mount, restart the
/// original AppImage. The next process then has its own mount after this one exits.
inline std::filesystem::path executableForRelaunch(
	const std::filesystem::path & executable, const char * appImage, const char * appDir)
{
	const auto absolute = std::filesystem::absolute(executable).lexically_normal();
#if defined(__linux__)
	if(appImage && *appImage && appDir && *appDir)
	{
		const std::filesystem::path image(appImage);
		const std::filesystem::path mount(appDir);
		if(image.is_absolute() && mount.is_absolute())
		{
			const auto relative = absolute.lexically_relative(mount.lexically_normal());
			if(!relative.empty() && relative != "." && *relative.begin() != std::filesystem::path(".."))
				return image.lexically_normal();
		}
	}
#endif
	return absolute;
}

/// A successful return means the replacement was started, not that it finished initialization.
inline std::uint64_t spawnImpl(const std::filesystem::path & executable, const std::string * token, bool autoSkip)
{
	if(executable.empty())
		throw std::invalid_argument("LAN relaunch executable path is empty");
	if(token && !isValidToken(*token))
		throw std::invalid_argument("LAN relaunch token must contain 64 lowercase hexadecimal characters");

	#if defined(__linux__)
	const auto absoluteExecutable = executableForRelaunch(executable, std::getenv("APPIMAGE"), std::getenv("APPDIR"));
#else
	const auto absoluteExecutable = std::filesystem::absolute(executable);
#endif
#ifdef _WIN32
	const std::wstring binary = absoluteExecutable.native();
	// Windows executable paths cannot contain double quotes. The token contains only hex digits.
	std::wstring command = L"\"" + binary + L"\"";
	if(token)
	{
		command += L" --lan-relaunch-token ";
		command.append(token->begin(), token->end());
		if(autoSkip)
			command += L" --autoSkip";
	}
	std::vector<wchar_t> writable(command.begin(), command.end());
	writable.push_back(L'\0');

	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process{};
	if(!CreateProcessW(binary.c_str(), writable.data(), nullptr, nullptr, FALSE, CREATE_NEW_PROCESS_GROUP,
		nullptr, nullptr, &startup, &process))
		throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Unable to spawn LAN relaunch client");

	const std::uint64_t pid = process.dwProcessId;
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return pid;
#else
	std::string binary = absoluteExecutable.native();
	std::string option = "--lan-relaunch-token";
	std::string marker = token ? *token : std::string{};
	std::string skipOption = "--autoSkip";
	char * withToken[] = {binary.data(), option.data(), marker.data(), autoSkip ? skipOption.data() : nullptr, nullptr};
	char * noToken[] = {binary.data(), nullptr};
	pid_t pid{};
	const int result = ::posix_spawn(&pid, binary.c_str(), nullptr, nullptr, token ? withToken : noToken, environ);
	if(result != 0)
		throw std::system_error(result, std::generic_category(), "Unable to spawn LAN relaunch client");
	return static_cast<std::uint64_t>(pid);
#endif
}
#endif

#if defined(VCMI_LAN_RELAUNCH_SUPPORTED)
inline std::uint64_t spawn(const std::filesystem::path & executable, const std::string & token, bool autoSkip = false)
{
	return spawnImpl(executable, &token, autoSkip);
}

/// The original mod preset is already restored; pass no one-shot LAN rejoin token.
inline std::uint64_t spawnRestoredPreset(const std::filesystem::path & executable)
{
	return spawnImpl(executable, nullptr, false);
}

/// Persist the one-shot marker before spawning; restore the player's preset if handoff fails.
/// The caller must release gameplay resources before using this handoff.
template<typename PersistMarker, typename RestorePreset>
inline std::uint64_t spawnWithRollback(const std::filesystem::path & executable,
	PersistMarker && persistMarker, RestorePreset && restorePreset, bool autoSkip = false)
{
	try
	{
		const std::string token = persistMarker();
		return spawn(executable, token, autoSkip);
	}
	catch(const std::exception & launchError)
	{
		try
		{
			restorePreset();
		}
		catch(const std::exception & restoreError)
		{
			throw std::runtime_error(std::string("LAN client relaunch failed: ") + launchError.what()
				+ "; original preset restoration also failed: " + restoreError.what());
		}
		throw;
	}
}
#endif
}
