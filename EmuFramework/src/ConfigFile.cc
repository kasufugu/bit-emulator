/*  This file is part of EmuFramework.

	Imagine is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Imagine is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with EmuFramework.  If not, see <http://www.gnu.org/licenses/> */

#include <imagine/config/macros.h>
#include <emuframework/EmuApp.hh>
#include <emuframework/Option.hh>
import configFile;
import imagine;

namespace EmuEx
{

constexpr SystemLogger log{"ConfigFile"};

constexpr bool colorSpaceIsValid(Gfx::ColorSpace val)
{
	return val == Gfx::ColorSpace::SRGB;
}

void EmuApp::saveConfigFile(FileIO &io)
{
	if(!io)
	{
		log.info("not writing config file");
		return;
	}
	writeConfigHeader(io);
	recentContent.writeConfig(io);
	if(!AppMeta::handlesRecentContent)
	{
		recentContent.writeContent(io);
	}
	libraryContent.writeContent(io);
	writeOptionValueIfNotDefault(io, imageEffectPixelFormat);
	writeOptionValueIfNotDefault(io, menuScale);
	writeOptionValueIfNotDefault(io, fontSize);
	writeOptionValueIfNotDefault(io, showsBluetoothScan);
	writeOptionValueIfNotDefault(io, showsNotificationIcon);
	writeOptionValueIfNotDefault(io, lowProfileOSNav);
	writeOptionValueIfNotDefault(io, hidesOSNav);
	writeOptionValueIfNotDefault(io, hidesStatusBar);
	writeOptionValueIfNotDefault(io, showsBundledGames);
	writeOptionValueIfNotDefault(io, frameInterval);
	writeOptionValueIfNotDefault(io, frameClockSource);
	writeOptionValueIfNotDefault(io, idleDisplayPowerSave);
	writeOptionValueIfNotDefault(io, confirmOverwriteState);
	writeOptionValueIfNotDefault(io, systemActionsIsDefaultMenu);
	writeOptionValueIfNotDefault(io, pauseUnfocused);
	writeOptionValueIfNotDefault(io, emuOrientation);
	writeOptionValueIfNotDefault(io, menuOrientation);
	writeOptionValue(io, CFGKEY_BACK_NAVIGATION, viewManager.needsBackControlOption());
	writeOptionValue(io, CFGKEY_SWAPPED_GAMEPAD_CONFIM, swappedConfirmKeysOption());
	writeOptionValue(io, CFGKEY_AUDIO_SOLO_MIX, audio.manager.soloMixOption());
	writeOptionValueIfNotDefault(io, windowDrawableConfig.pixelFormat);
	writeOptionValueIfNotDefault(io, windowDrawableConfig.colorSpace);
	writeOptionValueIfNotDefault(io, renderPixelFormat);
	writeOptionValueIfNotDefault(io, textureBufferMode);
	writeOptionValueIfNotDefault(io, showOnSecondScreen);
	writeOptionValueIfNotDefault(io, showHiddenFilesInPicker);
	writeOptionValueIfNotDefault(io, showsTitleBar);
	if constexpr(MOGA_INPUT)
	{
		if(mogaManagerPtr)
			writeOptionValue(io, CFGKEY_MOGA_INPUT_SYSTEM, true);
	}
	writeOptionValueIfNotDefault(io, useSustainedPerformanceMode);
	writeOptionValueIfNotDefault(io, keepBluetoothActive);
	writeOptionValueIfNotDefault(io, notifyOnInputDeviceChange);
	if(appContext().hasTranslucentSysUI() && !doesLayoutBehindSystemUI())
		writeOptionValue(io, CFGKEY_LAYOUT_BEHIND_SYSTEM_UI, false);
	writeOptionValueIfNotDefault(io, contentRotation);
	writeOptionValueIfNotDefault(io, CFGKEY_VIDEO_LANDSCAPE_ASPECT_RATIO, videoLayer.landscapeAspectRatio, defaultVideoAspectRatio());
	writeOptionValueIfNotDefault(io, CFGKEY_VIDEO_PORTRAIT_ASPECT_RATIO, videoLayer.portraitAspectRatio, defaultVideoAspectRatio());
	writeOptionValueIfNotDefault(io, CFGKEY_VIDEO_LANDSCAPE_OFFSET, videoLayer.landscapeOffset, 0);
	writeOptionValueIfNotDefault(io, CFGKEY_VIDEO_PORTRAIT_OFFSET, videoLayer.portraitOffset, 0);
	writeOptionValueIfNotDefault(io, fastModeSpeed);
	writeOptionValueIfNotDefault(io, slowModeSpeed);
	writeOptionValueIfNotDefault(io, CFGKEY_FRAME_RATE, outputTimingManager.frameRateOption(VideoSystem::NATIVE_NTSC), OutputTimingManager::autoOption);
	writeOptionValueIfNotDefault(io, CFGKEY_FRAME_RATE_PAL, outputTimingManager.frameRateOption(VideoSystem::PAL), OutputTimingManager::autoOption);
	inputManager.vController.writeConfig(io);
	autosaveManager.writeConfig(io);
	rewindManager.writeConfig(io);
	audio.writeConfig(io);
	videoLayer.writeConfig(io);
	if(overrideScreenFrameRate)
		writeOptionValue(io, CFGKEY_OVERRIDE_SCREEN_FRAME_RATE, overrideScreenFrameRate);
	writeOptionValueIfNotDefault(io, allowBlankFrameInsertion);
	if(Config::Bluetooth::scanCache && !bluetoothAdapter.useScanCache)
		writeOptionValue(io, CFGKEY_BLUETOOTH_SCAN_CACHE, false);
	writeOptionValueIfNotDefault(io, cpuAffinityMask);
	writeOptionValueIfNotDefault(io, cpuAffinityMode);
	writeOptionValueIfNotDefault(io, presentMode);
	if(emuWindow().supportsFrameClockSource(FrameClockSource::Screen))
		writeOptionValueIfNotDefault(io, outputFrameRateMode);
	writeStringOptionValue(io, CFGKEY_LAST_DIR, contentSearchPath);
	writeStringOptionValue(io, CFGKEY_SAVE_PATH, system().userSaveDirectory());
	writeStringOptionValue(io, CFGKEY_SCREENSHOTS_PATH, userScreenshotPath);
	writeStringOptionValue(io, CFGKEY_BACKUP_FOLDER_PATH, backupFolderPath);
	writeStringOptionValue(io, CFGKEY_BACKUP_FOLDER_REMOTE_ROOT, backupFolderRemoteRootCache);
	writeStringOptionValue(io, CFGKEY_BACKUP_FOLDER_DISPLAY_NAME, backupFolderDisplayName);
	// never persisted by the free package (Auto Backup is Pro-only)
	writeOptionValueIfNotDefault(io, CFGKEY_AUTO_BACKUP,
		isProAppPackage() && autoBackup, false);
	{
		std::string serialized;
		for(auto &[path, name] : folderDisplayNames)
		{
			if(path.find_first_of("\t\n") != std::string::npos ||
				name.find_first_of("\t\n") != std::string::npos)
				continue;
			serialized += path;
			serialized += '\t';
			serialized += name;
			serialized += '\n';
		}
		writeStringOptionValue(io, CFGKEY_FOLDER_DISPLAY_NAMES, serialized);
	}
	system().writeConfig(ConfigType::MAIN, io);
	inputManager.writeCustomKeyConfigs(io);
	inputManager.writeSavedInputDevices(appContext(), io);
	writeOptionValueIfNotDefault(io, showFrameTimingStats);
	writeOptionValueIfNotDefault(io, lowLatencyVideo);
	writeOptionValueIfNotDefault(io, touchPrevSize);
	writeOptionValueIfNotDefault(io, touchPrevAlpha);
	writeOptionValueIfNotDefault(io, touchPresetState);
	writeOptionValueIfNotDefault(io, menuDetail);
	writeOptionValueIfNotDefault(io, CFGKEY_REVIEW_SESSION_COUNT,
		reviewSessionCount, 0);
	writeOptionValueIfNotDefault(io, CFGKEY_REVIEW_PROMPT_STATE,
		reviewPromptState, 0);
	writeOptionValueIfNotDefault(io, CFGKEY_REVIEW_LAST_SHOWN_SESSION,
		reviewLastShownSession, 0);
	// keep legacy Simple Menus / Developer Settings keys in sync for downgrades
	writeOptionValue(io, CFGKEY_SIMPLE_MENUS, menuDetail == MenuDetail::Simple);
	writeOptionValue(io, CFGKEY_DEVELOPER_SETTINGS, menuDetail == MenuDetail::Advanced);
}

EmuApp::ConfigParams EmuApp::loadConfigFile(ApplicationContext ctx)
{
	auto configFilePath = FS::pathString(ctx.supportPath(), "config");
	// move config files from old locations
	if(Config::envIsLinux)
	{
		auto oldConfigFilePath = FS::pathString(ctx.assetPath(), "config");
		if(FS::exists(oldConfigFilePath))
		{
			log.info("moving config file from app path to support path");
			FS::rename(oldConfigFilePath, configFilePath);
		}
	}
	#ifdef CONFIG_OS_IOS
	if(ctx.isSystemApp())
	{
		const char *oldConfigDir = "/User/Library/Preferences/explusalpha.com";
		auto oldConfigFilePath = FS::pathString(oldConfigDir, AppMeta::configFilename);
		if(FS::exists(oldConfigFilePath))
		{
			log.info("moving config file from prefs path to support path");
			FS::rename(oldConfigFilePath, configFilePath);
		}
		if(!FS::directoryItems(oldConfigDir))
		{
			log.info("removing old empty config directory");
			FS::remove(oldConfigDir);
		}
	}
	#endif
	ConfigParams appConfig{};
	Gfx::DrawableConfig pendingWindowDrawableConf{};
	bool hasMenuDetail{};
	bool hasLegacyMenuSwitches{};
	bool legacySimpleMenus{true};
	bool legacyDeveloperSettings{};
	readConfigKeys(FileUtils::bufferFromPath(configFilePath, {.test = true}),
		[&](auto key, auto &io) -> bool
		{
			switch(key)
			{
				default:
				{
					if(system().readConfig(ConfigType::MAIN, io, key))
						return true;
					if(inputManager.vController.readConfig(*this, io, key))
						return true;
					if(autosaveManager.readConfig(io, key))
						return true;
					if(rewindManager.readConfig(io, key))
						return true;
					if(audio.readConfig(io, key))
						return true;
					if(recentContent.readConfig(io, key))
						return true;
					if(videoLayer.readConfig(io, key))
						return true;
					log.info("skipping key:{}", key);
					return false;
				}
				case CFGKEY_RECENT_CONTENT_V2:
					return AppMeta::handlesRecentContent ? system().readConfig(ConfigType::MAIN, io, key) : recentContent.readContent(io, system());
				case CFGKEY_LIBRARY_CONTENT:
					return libraryContent.readContent(io);
				case CFGKEY_REVIEW_SESSION_COUNT:
					return readOptionValue<int>(io, [this](int v)
						{ reviewSessionCount = std::max(v, 0); });
				case CFGKEY_REVIEW_PROMPT_STATE:
					return readOptionValue<int>(io, [this](int v)
						{ reviewPromptState = std::clamp(v, 0, 3); });
				case CFGKEY_REVIEW_LAST_SHOWN_SESSION:
					return readOptionValue<int>(io, [this](int v)
						{ reviewLastShownSession = std::max(v, 0); });
				case CFGKEY_FRAME_INTERVAL: return readOptionValue(io, frameInterval);
				case CFGKEY_FRAME_RATE: return readOptionValue<FrameDuration>(io, [&](auto &&val){outputTimingManager.setFrameRateOption(VideoSystem::NATIVE_NTSC, val);});
				case CFGKEY_FRAME_RATE_PAL: return readOptionValue<FrameDuration>(io, [&](auto &&val){outputTimingManager.setFrameRateOption(VideoSystem::PAL, val);});
				case CFGKEY_LAST_DIR:
					return readStringOptionValue<FS::PathString>(io, [&](auto &&path){contentSearchPath = path;});
				case CFGKEY_FONT_Y_SIZE: return readOptionValue(io, fontSize);
				case CFGKEY_GAME_ORIENTATION: return readOptionValue(io, emuOrientation);
				case CFGKEY_MENU_ORIENTATION: return readOptionValue(io, menuOrientation);
				case CFGKEY_MENU_SCALE: return readOptionValue(io, menuScale);
				case CFGKEY_SHOW_ON_2ND_SCREEN: return readOptionValue(io, showOnSecondScreen);
				case CFGKEY_IMAGE_EFFECT_PIXEL_FORMAT: return readOptionValue(io, imageEffectPixelFormat);
				case CFGKEY_RENDER_PIXEL_FORMAT: return EmuSystem::canRenderMultipleFormats() ? readOptionValue(io, renderPixelFormat) : false;
				case CFGKEY_SWAPPED_GAMEPAD_CONFIM:
					setSwappedConfirmKeys(readOptionValue<bool>(io));
					return true;
				case CFGKEY_PAUSE_UNFOCUSED: return readOptionValue(io, pauseUnfocused);
				case CFGKEY_NOTIFICATION_ICON: return canShowNotificationIcon(ctx) ? readOptionValue(io, showsNotificationIcon) : false;
				case CFGKEY_TITLE_BAR: return readOptionValue(io, showsTitleBar);
				case CFGKEY_BACK_NAVIGATION: return readOptionValue(io, viewManager.needsBackControl);
				case CFGKEY_SYSTEM_ACTIONS_IS_DEFAULT_MENU: return readOptionValue(io, systemActionsIsDefaultMenu);
				case CFGKEY_IDLE_DISPLAY_POWER_SAVE: return readOptionValue(io, idleDisplayPowerSave);
				case CFGKEY_HIDE_STATUS_BAR: return readOptionValue(io, hidesStatusBar);
				case CFGKEY_LAYOUT_BEHIND_SYSTEM_UI:
					return ctx.hasTranslucentSysUI() ? readOptionValue(io, layoutBehindSystemUI) : false;
				case CFGKEY_CONFIRM_OVERWRITE_STATE: return readOptionValue(io, confirmOverwriteState);
				case CFGKEY_FAST_MODE_SPEED: return readOptionValue(io, fastModeSpeed);
				case CFGKEY_SLOW_MODE_SPEED: return readOptionValue(io, slowModeSpeed);
				case CFGKEY_NOTIFY_INPUT_DEVICE_CHANGE: return readOptionValue(io, notifyOnInputDeviceChange);
				case CFGKEY_MOGA_INPUT_SYSTEM:
					return MOGA_INPUT ? readOptionValue<bool>(io, [&](auto on){setMogaManagerActive(on, false);}) : false;
				case CFGKEY_TEXTURE_BUFFER_MODE: return readOptionValue(io, textureBufferMode);
				case CFGKEY_LOW_PROFILE_OS_NAV: return readOptionValue(io, lowProfileOSNav);
				case CFGKEY_HIDE_OS_NAV: return readOptionValue(io, hidesOSNav);
				case CFGKEY_SUSTAINED_PERFORMANCE_MODE: return appContext().hasSustainedPerformanceMode()
					&& readOptionValue(io, useSustainedPerformanceMode);
				case CFGKEY_KEEP_BLUETOOTH_ACTIVE: return Config::Input::BLUETOOTH && readOptionValue(io, keepBluetoothActive);
				case CFGKEY_SHOW_BLUETOOTH_SCAN: return Config::Input::BLUETOOTH && readOptionValue(io, showsBluetoothScan);
				case CFGKEY_BLUETOOTH_SCAN_CACHE: return Config::Bluetooth::scanCache
					&& readOptionValue<bool>(io, [this](auto on){ bluetoothAdapter.useScanCache = on; });
				case CFGKEY_CPU_AFFINITY_MASK: return readOptionValue(io, cpuAffinityMask);
				case CFGKEY_CPU_AFFINITY_MODE: return readOptionValue(io, cpuAffinityMode);
				case CFGKEY_RENDERER_PRESENT_MODE: return readOptionValue(io, presentMode);
				case CFGKEY_OUTPUT_FRAME_RATE_MODE: return readOptionValue(io, outputFrameRateMode);
				case CFGKEY_FRAME_CLOCK: return readOptionValue(io, frameClockSource);
				case CFGKEY_AUDIO_SOLO_MIX:
					audio.manager.setSoloMix(readOptionValue<bool>(io));
					return true;
				case CFGKEY_SAVE_PATH:
					return readStringOptionValue<FS::PathString>(io, [&](auto &&path){system().setUserSaveDirectory(path);});
				case CFGKEY_SCREENSHOTS_PATH: return readStringOptionValue(io, userScreenshotPath);
			case CFGKEY_BACKUP_FOLDER_PATH: return readStringOptionValue(io, backupFolderPath);
		case CFGKEY_BACKUP_FOLDER_REMOTE_ROOT: return readStringOptionValue(io, backupFolderRemoteRootCache);
			case CFGKEY_BACKUP_FOLDER_DISPLAY_NAME: return readStringOptionValue(io, backupFolderDisplayName);
			case CFGKEY_AUTO_BACKUP:
				// a saved On only takes effect in the Pro package
				return readOptionValue<bool>(io,
					[this](bool on) { autoBackup = on && isProAppPackage(); });
			case CFGKEY_FOLDER_DISPLAY_NAMES:
				return readStringOptionValue<std::string>(io, [&](std::string_view serialized)
				{
					while(serialized.size())
					{
						auto lineEnd = serialized.find('\n');
						auto line = serialized.substr(0, lineEnd);
						serialized = lineEnd == std::string_view::npos ?
							std::string_view{} : serialized.substr(lineEnd + 1);
						if(auto tab = line.find('\t'); tab != std::string_view::npos)
							rememberFolderDisplayName(line.substr(0, tab), line.substr(tab + 1));
					}
				});
				case CFGKEY_SHOW_BUNDLED_GAMES: return AppMeta::hasBundledGames() ? readOptionValue(io, showsBundledGames) : false;
				case CFGKEY_WINDOW_PIXEL_FORMAT: return readOptionValue(io, pendingWindowDrawableConf.pixelFormat, windowPixelFormatIsValid);
				case CFGKEY_VIDEO_COLOR_SPACE: return readOptionValue(io, pendingWindowDrawableConf.colorSpace, colorSpaceIsValid);
				case CFGKEY_SHOW_HIDDEN_FILES: return readOptionValue(io, showHiddenFilesInPicker);
				case CFGKEY_OVERRIDE_SCREEN_FRAME_RATE: return readOptionValue(io, overrideScreenFrameRate);
				case CFGKEY_BLANK_FRAME_INSERTION: return readOptionValue(io, allowBlankFrameInsertion);
				case CFGKEY_CONTENT_ROTATION: return readOptionValue(io, contentRotation);
				case CFGKEY_VIDEO_LANDSCAPE_ASPECT_RATIO: return readOptionValue(io, videoLayer.landscapeAspectRatio, isValidAspectRatio);
				case CFGKEY_VIDEO_PORTRAIT_ASPECT_RATIO: return readOptionValue(io, videoLayer.portraitAspectRatio, isValidAspectRatio);
				case CFGKEY_VIDEO_LANDSCAPE_OFFSET: return readOptionValue(io, videoLayer.landscapeOffset, [](auto v){return v >= -4096 && v <= 4096;});
				case CFGKEY_VIDEO_PORTRAIT_OFFSET: return readOptionValue(io, videoLayer.portraitOffset, [](auto v){return v >= -4096 && v <= 4096;});
				case CFGKEY_INPUT_KEY_CONFIGS_V2: return inputManager.readCustomKeyConfig(io);
				case CFGKEY_INPUT_DEVICE_CONFIGS: return inputManager.readSavedInputDevices(io);
				case CFGKEY_SHOW_FRAME_TIMING_STATS: return readOptionValue(io, showFrameTimingStats);
				case CFGKEY_LOW_LATENCY_VIDEO: return readOptionValue(io, lowLatencyVideo);
				case CFGKEY_TOUCH_PREV_SIZE: return readOptionValue(io, touchPrevSize);
				case CFGKEY_TOUCH_PREV_ALPHA: return readOptionValue(io, touchPrevAlpha);
				case CFGKEY_TOUCH_PRESET_STATE: return readOptionValue(io, touchPresetState);
				case CFGKEY_MENU_DETAIL:
					hasMenuDetail = readOptionValue(io, menuDetail);
					return hasMenuDetail;
				case CFGKEY_SIMPLE_MENUS:
					hasLegacyMenuSwitches = true;
					return readOptionValue(io, legacySimpleMenus);
				case CFGKEY_DEVELOPER_SETTINGS:
					hasLegacyMenuSwitches = true;
					return readOptionValue(io, legacyDeveloperSettings);
			}
			return false;
		});

	// migrate legacy Simple Menus / Developer Settings switches to Menu Detail
	if(!hasMenuDetail && hasLegacyMenuSwitches)
	{
		menuDetail = legacyDeveloperSettings ? MenuDetail::Advanced
			: legacySimpleMenus ? MenuDetail::Simple : MenuDetail::Normal;
	}

	// apply any pending read options
	if(pendingWindowDrawableConf)
	{
		if(pendingWindowDrawableConf.colorSpace != Gfx::ColorSpace{} && pendingWindowDrawableConf.pixelFormat != PixelFmtRGBA8888)
			pendingWindowDrawableConf.colorSpace = {};
		windowDrawableConfig = pendingWindowDrawableConf;
	}

	return appConfig;
}

void EmuApp::setMenuDetail(MenuDetail detail)
{
	menuDetail = detail;
	// save immediately: config is otherwise only written on exit, so a
	// force-stop / reinstall / kill before exit would revert to Simple
	saveConfigFile(appContext());
}

void EmuApp::saveConfigFile(ApplicationContext ctx)
{
	auto configFilePath = FS::pathString(ctx.supportPath(), "config");
	try
	{
		FileIO file{configFilePath, OpenFlags::newFile()};
		saveConfigFile(file);
	}
	catch(...)
	{
		log.error("error writing config file");
	}
}

}
