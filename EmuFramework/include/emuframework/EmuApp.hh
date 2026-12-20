#pragma once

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

#include <emuframework/defs.hh>
#include <emuframework/EmuSystem.hh>
#include <emuframework/EmuSystemTask.hh>
#include <emuframework/EmuAudio.hh>
#include <emuframework/EmuVideo.hh>
#include <emuframework/EmuVideoLayer.hh>
#include <emuframework/EmuInput.hh>
#include <emuframework/EmuOptions.hh>
#include <emuframework/AutosaveManager.hh>
#include <emuframework/RecentContent.hh>
#include <emuframework/LibraryContent.hh>
#include <emuframework/RewindManager.hh>
#include <emuframework/AssetManager.hh>
#include <emuframework/InputManager.hh>
#include <emuframework/AppMeta.hh>
#include <emuframework/BackupFolder.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/input/inputDefs.hh>
#include <imagine/input/android/MogaManager.hh>
#include <imagine/gui/ViewManager.hh>
#include <imagine/gui/ToastView.hh>
#include <imagine/gui/AlertView.hh>
#include <imagine/fs/FSDefs.hh>
#include <imagine/base/ApplicationContext.hh>
#include <imagine/base/Application.hh>
#include <imagine/base/VibrationManager.hh>
#include <imagine/base/PerformanceHintManager.hh>
#include <imagine/base/GameManager.hh>
#include <imagine/audio/Manager.hh>
#include <imagine/gfx/Renderer.hh>
#include <imagine/data-type/image/PixmapWriter.hh>
#include <imagine/bluetooth/BluetoothAdapter.hh>
#include <imagine/font/Font.hh>
#include <imagine/util/used.hh>
#include <imagine/util/enum.hh>
#endif
#ifndef IG_USE_MODULE_STD
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>
#endif

#ifndef IG_USE_MODULE_IMAGINE
namespace IG
{
class FileIO;
class BasicNavView;
}
#endif

namespace EmuEx
{

struct MainWindowData;
class EmuMainMenuView;
class EmuViewController;
class Cheat;
class CheatsView;
class BaseEditCheatsView;

struct DrawableConfig
{
	Property<PixelFormat, CFGKEY_WINDOW_PIXEL_FORMAT> pixelFormat;
	Property<Gfx::ColorSpace, CFGKEY_VIDEO_COLOR_SPACE> colorSpace;

	constexpr DrawableConfig() = default;
	constexpr DrawableConfig(Gfx::DrawableConfig c)
	{
		pixelFormat.setUnchecked(c.pixelFormat);
		colorSpace.setUnchecked(c.colorSpace);
	}
	constexpr operator Gfx::DrawableConfig() const { return {.pixelFormat = pixelFormat, .colorSpace = colorSpace}; }
};

class EmuApp : public Application
{
public:
	using CreateSystemCompleteDelegate = DelegateFunc<void (const Input::Event &)>;
	using NavView = AppNavView;

	enum class ViewID
	{
		MAIN_MENU,
		SYSTEM_ACTIONS,
		VIDEO_OPTIONS,
		AUDIO_OPTIONS,
		SYSTEM_OPTIONS,
		FILE_PATH_OPTIONS,
		GUI_OPTIONS,
	};

	EmuApp(ApplicationInitParams, ApplicationContext &);

	// optional sub-class API functions
	bool willCreateSystem(ViewAttachParams, const Input::Event &);

	void mainInitCommon(ApplicationInitParams, ApplicationContext);
	void createSystemWithMedia(IO, CStringView path, std::string_view displayName,
		const Input::Event &, EmuSystemCreateParams, ViewAttachParams, CreateSystemCompleteDelegate);
	void closeSystem();
	void closeSystemWithoutSave();
	// Capture the current frame as the game-list thumbnail next to the ROM
	// file. Called when closing content and when backgrounding, never
	// during play, so it adds no per-frame cost.
	void captureContentThumbnail();
	void reloadSystem(EmuSystemCreateParams params = {});
	void onSystemCreated();
	void promptSystemReloadDueToSetOption(ViewAttachParams, const Input::Event &, EmuSystemCreateParams params = {});
	void pushAndShowModalView(std::unique_ptr<View> v, const Input::Event &);
	void pushAndShowModalView(std::unique_ptr<View> v);
	// Open only the system folder picker, without pushing any view
	// underneath it. The picked folder is delivered to the delegate
	// from the document-picked event; cancelling just clears the
	// pending delegate on resume, leaving the opening screen as-is.
	// Returns false when no system picker is available (caller falls
	// back to the in-app FSPicker) or one is already pending.
	using SystemDirectoryPickerDelegate =
		std::function<void(CStringView path, std::string_view displayName)>;
	bool showSystemDirectoryPicker(SystemDirectoryPickerDelegate);
	// Same pending-delegate delivery as the directory picker, but
	// opens the system document (single file) picker. Used by the
	// Library's Add Files; returns false when unavailable.
	bool showSystemDocumentPicker(SystemDirectoryPickerDelegate, const char *purpose = "");
	// Same pending-delegate delivery, but the system picker only
	// offers images. Used by the Library cover picker.
	bool showSystemImagePicker(SystemDirectoryPickerDelegate);
	// Persist the config file now (e.g. after a Library scan, so a
	// force-stop before exit doesn't lose the scanned list)
	void saveConfig();
	// Display names captured when a folder was picked, keyed by
	// path/URI, so folder labels (Saves/Screenshots/Cheats/Patches/
	// Palettes/Backup/...) never query the SAF provider on the main
	// thread or show an opaque document ID / "Selected Folder".
	void rememberFolderDisplayName(std::string_view path, std::string_view displayName);
	std::string_view folderDisplayName(std::string_view path) const;
	void popModalViews();
	void popMenuToRoot();
	void showSystemActionsViewFromSystem(ViewAttachParams, const Input::Event &);
	void showLastViewFromSystem(ViewAttachParams, const Input::Event &);
	void showExitAlert(ViewAttachParams, const Input::Event &);
	void showEmulation();
	void startEmulation();
	void pauseEmulation();
	void showUI(bool updateTopView = true);
	void launchSystem(const Input::Event &);
	// Backup folder (see BackupFolder.cc). Manual all-games backup /
	// restore (Back Up Now / Restore in Options > File Paths > Backup)
	// in both free and Pro, confirming before restore overwrites
	// local files. Auto Backup (Pro-only, autoBackup option) backs up
	// just the closing game on Close Content and when switching
	// directly to another game; restore is always
	// manual. The stored settings keys date from the earlier
	// backup-folder prototype, so a folder picked there carries over.
	bool backupFolderConfigured() const;
	// contentName empty = all games (manual); set = that game only
	// (Auto Backup). Captured before the content closes.
	std::optional<BackupFolderJob> captureBackupFolderJob(
		std::string_view contentName = {});
	void startManualBackup(const Input::Event &,
		BackupDirection direction = BackupDirection::Backup);
	// Auto Backup entry point, called before closeSystem() from the
	// Close Content confirmation and from createSystemWithMedia()
	// when switching directly to another game (nextContentPath set;
	// reopening the same game is skipped so the copy cannot race
	// the new session's writes to the same files). No-op unless the
	// option is on, this is the Pro package, a backup folder is
	// set, and a game is loaded. Jobs queue and coalesce per game
	// (see BackupFolder.cc); the copy runs on the worker thread
	// after the content has closed, so closing/switching never
	// waits on a slow cloud folder.
	void autoBackupOnContentClose(std::string_view nextContentPath = {});
private:
	void launchSystemNow(const Input::Event &);
	void runBackupFolderJobAsync(BackupFolderJob, bool allowLocalOverwrite,
		BackupDirection, std::function<void(const BackupFolderResult &)> onDone);
	void confirmAndRunBackupFolderJob(BackupFolderJob, const Input::Event &,
		std::function<void(const BackupFolderResult &)> onDone,
		bool offerReselect = false,
		BackupDirection direction = BackupDirection::Backup);
	// system folder picker to re-select the backup folder after it
	// became inaccessible; on success the operation is retried
	void reselectBackupFolder(const Input::Event &,
		BackupDirection direction = BackupDirection::Backup);
	// Auto Backup queue (main thread only): rapid game switching
	// enqueues one job per game, a repeat of a still-pending game
	// replaces its job, and jobs run one at a time so the status
	// banner has a single owner for the whole batch.
	void pumpAutoBackupQueue();
	std::vector<BackupFolderJob> pendingAutoBackups;
	bool autoBackupActive{};
	bool autoBackupOwnsStatus{};
	bool autoBackupBatchError{};
	int autoBackupBatchDone{};
	int autoBackupBatchCopied{};
	int autoBackupBatchSkipped{};
	std::string autoBackupLastDone;
	SystemDirectoryPickerDelegate pendingSystemDirectoryPicker;
public:
	static bool hasArchiveExtension(std::string_view name);
	void unpostMessage();
	void printScreenshotResult(bool success);
	FS::PathString contentSavePath(std::string_view name) const;
	FS::PathString contentSaveFilePath(std::string_view ext) const;
	void setupStaticBackupMemoryFile(FileIO &, std::string_view ext, size_t staticSize, uint8_t initValue = 0) const;
	void readState(std::span<uint8_t> buff);
	size_t writeState(std::span<uint8_t> buff, SaveStateFlags = {});
	DynArray<uint8_t> saveState();
	bool saveState(CStringView path, bool notify);
	bool saveStateWithSlot(int slot, bool notify);
	bool loadState(CStringView path);
	bool loadStateWithSlot(int slot);
	bool shouldOverwriteExistingState() const;
	int stateSlot() const { return saveStateSlot; }
	void setStateSlot(int slot)
	{
		if(slot < 0) slot = 9;
		if(slot > 9) slot = 0;
		system().sessionOptionSet();
		saveStateSlot = slot;
	}
	void decStateSlot() { setStateSlot(saveStateSlot - 1); }
	void incStateSlot() { setStateSlot(saveStateSlot + 1); }
	std::string_view stateSlotName() { return system().stateSlotName(stateSlot()); }
	FS::PathString inContentSearchPath(std::string_view name) const;
	FS::PathString validSearchPath(const FS::PathString &) const;
	static void updateLegacySavePath(ApplicationContext, CStringView path);
	auto screenshotDirectory() const { return system().userPath(userScreenshotPath); }
	std::unique_ptr<View> makeCustomView(ViewAttachParams attach, ViewID id);
	bool handleKeyInput(KeyInfo i, const Input::Event &srcEvent) { return inputManager.handleKeyInput(*this, i, srcEvent); }
	bool handleAppActionKeyInput(InputAction a, const Input::Event &srcEvent) { return inputManager.handleAppActionKeyInput(*this, a, srcEvent); }
	void handleSystemKeyInput(KeyInfo i, Input::Action a, uint32_t metaState = 0, SystemKeyInputFlags flags = {}) { inputManager.handleSystemKeyInput(*this, i, a, metaState, flags); }
	void resetInput();
	void setRunSpeed(double speed);
	void saveSessionOptions();
	void loadSessionOptions();
	bool hasSavedSessionOptions();
	void resetSessionOptions();
	void deleteSessionOptions();
	[[nodiscard]]
	EmuSystemTask::SuspendContext suspendEmulationThread();
	void startAudio();
	EmuViewController &viewController();
	const EmuViewController &viewController() const;
	ToastView &toastView();
	const Screen &emuScreen() const;
	Window &emuWindow();
	const Window &emuWindow() const;
	void updateFrameRate();
	void setDisabledInputKeys(std::span<const KeyCode> keys);
	void unsetDisabledInputKeys();
	Gfx::TextureSpan asset(AssetID id) const { return assetManager.get(renderer, id); }
	Gfx::TextureSpan asset(AssetDesc desc) const { return assetManager.get(renderer, desc); }
	Gfx::TextureSpan collectTextCloseAsset() const { return assetManager.collectTextCloseAsset(renderer); }
	VController &defaultVController() { return inputManager.vController; }
	std::unique_ptr<View> makeView(ViewAttachParams, ViewID);
	std::unique_ptr<YesNoAlertView> makeCloseContentView();
	void applyOSNavStyle(ApplicationContext, bool inEmu);
	void setCPUNeedsLowLatency(ApplicationContext, bool needed);
	void reportFrameWorkDuration(Nanoseconds);
	void renderSystemFramebuffer(EmuVideo &);
	void renderSystemFramebuffer() { renderSystemFramebuffer(video); }
	bool writeScreenshot(PixmapView, CStringView path);
	FS::PathString makeNextScreenshotFilename();
	bool mogaManagerIsActive() const { return bool(mogaManagerPtr); }
	void setMogaManagerActive(bool on, bool notify);
	void setMenuDetail(MenuDetail);
	// write the config file immediately instead of waiting for exit
	// (review prompt state must survive a force-stop)
	void saveConfigNow() { saveConfigFile(appContext()); }
	void closeBluetoothConnections();
	ViewAttachParams attachParams();
	Viewport makeViewport(const Window &win) const;
	void setEmuViewOnExtraWindow(bool on, Screen &);
	void record(FrameTimingStatEvent, SteadyClockTimePoint t = {});
	void runBenchmarkOneShot(EmuVideo &);
	void onSelectFileFromPicker(IO, CStringView path, std::string_view displayName,
		const Input::Event &, EmuSystemCreateParams, ViewAttachParams);
	void handleOpenFileCommand(CStringView path);
	EmuSystem &system();
	const EmuSystem &system() const;
	ApplicationContext appContext() const { return system().appContext(); }
	static EmuApp &get(ApplicationContext);
	MainWindowData &mainWindowData() const;

	// Video Options
	bool setWindowDrawableConfig(Gfx::DrawableConfig);
	PixelFormat windowPixelFormat() const;
	void setRenderPixelFormat(PixelFormat);
	bool setVideoAspectRatio(float val);
	float videoAspectRatio() const;
	float defaultVideoAspectRatio() const;
	PixelFormat videoEffectPixelFormat() const;
	bool setContentScale(uint8_t val);
	bool setMenuScale(int8_t val);
	bool supportsShowOnSecondScreen(ApplicationContext ctx) { return ctx.androidSDK() >= 17; }
	void setContentRotation(Rotation);
	void updateVideoContentRotation();
	void updateContentRotation();
	Gfx::PresentMode effectivePresentMode() const
	{
		if(effectiveFrameClockSource() == FrameClockSource::Renderer)
			return Gfx::PresentMode::Auto;
		return presentMode;
	};
	FrameClockSource effectiveFrameClockSource() const
	{
		return emuWindow().evalFrameClockSource(frameClockSource, FrameClockUsage::fixedRate);
	};
	OutputFrameRateMode effectiveOutputFrameRateMode() const
	{
		return outputFrameRateMode == OutputFrameRateMode::Auto ?
			(emuScreen().frameRateIsReliable() ? OutputFrameRateMode::Screen : OutputFrameRateMode::Detect) : outputFrameRateMode;
	};

	// System Options
	bool setAltSpeed(AltSpeedMode mode, int16_t speed);
	int16_t altSpeed(AltSpeedMode mode) const { return mode == AltSpeedMode::slow ? slowModeSpeed.value() : fastModeSpeed.value(); }
	double altSpeedAsDouble(AltSpeedMode mode) const { return altSpeed(mode) / 100.; }
	void setCPUAffinity(int cpuNumber, bool on);
	bool cpuAffinity(int cpuNumber) const;
	void applyCPUAffinity(bool active);

	// GUI Options
	void setIdleDisplayPowerSave(bool on);
	bool setFontSize(int size); // size in micro-meters
	void applyFontSize(Window &win);
	Data::FontSettings fontSettings(Window &win) const;
	void setShowsTitleBar(bool on);
	void setLowProfileOSNavMode(InEmuTristate mode);
	void setHideOSNavMode(InEmuTristate mode);
	void setHideStatusBarMode(InEmuTristate mode);
	void setEmuOrientation(Orientations);
	void setMenuOrientation(Orientations);
	void setShowsBundledGames(bool);
	auto canShowNotificationIcon(ApplicationContext ctx) { return Config::envIsAndroid && ctx.androidSDK() < 17; }
	void setShowsBluetoothScanItems(bool on);
	void setLayoutBehindSystemUI(bool);
	bool doesLayoutBehindSystemUI() const { return layoutBehindSystemUI; };
	void setLowLatencyVideo(bool);

	void postMessage(UTF16Convertible auto &&msg)
	{
		postMessage(false, IG_forward(msg));
	}

	void postMessage(bool error, UTF16Convertible auto &&msg)
	{
		postMessage(3, error, IG_forward(msg));
	}

	void postMessage(int secs, bool error, UTF16Convertible auto &&msg)
	{
		auto suspendCtx = suspendEmulationThread();
		toastView().post(IG_forward(msg), secs, error);
	}

	void postErrorMessage(UTF16Convertible auto &&msg)
	{
		postMessage(true, IG_forward(msg));
	}

	void postErrorMessage(int secs, UTF16Convertible auto &&msg)
	{
		postMessage(secs, true, IG_forward(msg));
	}

	void forEachKeyConfig(Input::Map map, auto&& func) const
	{
		for(auto& confPtr : inputManager.customKeyConfigs)
		{
			auto& conf = *confPtr;
			if(conf.desc().map == map)
			{
				func(conf);
			}
		}
		for(const auto& conf: AppMeta::defaultKeyConfigs())
		{
			if(conf.map == map)
			{
				func(conf);
			}
		}
	}

public:
	Data::FontManager fontManager;
	mutable Gfx::Renderer renderer;
	ViewManager viewManager;
	// Game-name faces for the Library/Recent Name Size setting:
	// Small = 0.8x and Large = 1.25x the default face size,
	// kept in sync by applyFontSize()
	Gfx::GlyphTextureSet nameSmallFace;
	Gfx::GlyphTextureSet nameLargeFace;
	EmuAudio audio;
	EmuVideo video;
	EmuVideoLayer videoLayer;
	AutosaveManager autosaveManager{*this};
	InputManager inputManager;
	RewindManager rewindManager{*this};
	AssetManager assetManager;
	FrameTimingStats frameTimingStats;
	OutputTimingManager outputTimingManager;
	EmuSystemTask systemTask{*this};
	[[no_unique_address]] VibrationManager vibrationManager;
	[[no_unique_address]] GameManager gameManager;
	DrawableConfig windowDrawableConfig;
	BluetoothAdapter bluetoothAdapter;
	RecentContent recentContent;
	LibraryContent libraryContent;
	// Review prompt state (PromoDialogs.cc): closed-game session
	// count, prompt state (0 = never shown, 1..2 = shown that many
	// times, 3 = done) and the session count when last shown.
	int reviewSessionCount{};
	int reviewPromptState{};
	int reviewLastShownSession{};
	// runtime only: a Pro dialog was shown since app launch, so the
	// review prompt stays quiet for the rest of this session
	bool proDialogShownThisSession{};
	FS::PathString contentSearchPath;
	std::string userScreenshotPath;
	std::string backupFolderPath;
	// Folder name captured when the backup folder was picked, so the
	// File Paths label never has to query the SAF provider (which
	// can stall the main thread) or show an opaque document ID.
	std::string backupFolderDisplayName;
	std::map<std::string, std::string, std::less<>> folderDisplayNames;
	// last resolved backup remote root, serialized as
	// backupFolderPath \t shortSystemName \t contentName \t remoteRootUri;
	// lets backup reuse the provider-assigned folder URI instead of
	// finding it by listing the parent (see BackupFolderJob)
	std::string backupFolderRemoteRootCache;
	std::atomic_int backupFolderRunning{};
	Property<PixelFormat, CFGKEY_RENDER_PIXEL_FORMAT,
	{
		.isValid = renderPixelFormatIsValid
	}> renderPixelFormat;
	ConditionalProperty<Config::cpuAffinity, CPUMask, CFGKEY_CPU_AFFINITY_MASK> cpuAffinityMask;
	Property<int16_t, CFGKEY_FAST_MODE_SPEED,
	{
		.defaultValue = 800, .isValid = isValidFastSpeed
	}> fastModeSpeed;
	Property<int16_t, CFGKEY_SLOW_MODE_SPEED,
	{
		.defaultValue = 50, .isValid = isValidSlowSpeed
	}> slowModeSpeed;
	Property<int16_t, CFGKEY_FONT_Y_SIZE,
	{
		.defaultValue = Config::MACHINE_IS_PANDORA ? 6500 : (Config::envIsIOS || Config::envIsAndroid) ? 3000 : 8000,
		.mutableDefault = true,
		.isValid = isValidFontSize
	}> fontSize;
	Property<int8_t, CFGKEY_FRAME_INTERVAL,
	{
		.defaultValue = 1, .isValid = isValidFrameInterval
	}> frameInterval;
	ConditionalProperty<Config::envIsAndroid, bool, CFGKEY_NOTIFICATION_ICON,
	{
		.defaultValue = true, .mutableDefault = true
	}> showsNotificationIcon;
	ConditionalProperty<CAN_HIDE_TITLE_BAR, bool, CFGKEY_TITLE_BAR,
	{
		.defaultValue = true
	}> showsTitleBar;
	ConditionalProperty<Config::NAVIGATION_BAR, InEmuTristate, CFGKEY_LOW_PROFILE_OS_NAV,
	{
		.defaultValue = InEmuTristate::InEmu
	}> lowProfileOSNav;
	ConditionalProperty<Config::NAVIGATION_BAR, InEmuTristate, CFGKEY_HIDE_OS_NAV,
	{
		.defaultValue = InEmuTristate::Off, .mutableDefault = true
	}> hidesOSNav;
	ConditionalProperty<Config::STATUS_BAR, InEmuTristate, CFGKEY_HIDE_STATUS_BAR,
	{
		.defaultValue = InEmuTristate::InEmu
	}> hidesStatusBar;
	Property<Orientations, CFGKEY_GAME_ORIENTATION> emuOrientation;
	Property<Orientations, CFGKEY_MENU_ORIENTATION> menuOrientation;
	Property<bool, CFGKEY_SHOW_BUNDLED_GAMES,
	{
		.defaultValue = true
	}> showsBundledGames;
	Property<MenuDetail, CFGKEY_MENU_DETAIL,
	{
		.defaultValue = MenuDetail::Simple
	}> menuDetail;
	Property<int16_t, CFGKEY_TOUCH_PREV_SIZE,
	{
		.defaultValue = 0, .isValid = isValidTouchPrevSize
	}> touchPrevSize;
	Property<int, CFGKEY_TOUCH_PREV_ALPHA,
	{
		.defaultValue = -1, .isValid = isValidWithMinMax<-1, 255>
	}> touchPrevAlpha;
	// last touch button preset action: 0-4 preset, 5 custom, -1 unset (derive from values)
	Property<int, CFGKEY_TOUCH_PRESET_STATE,
	{
		.defaultValue = -1, .isValid = isValidWithMinMax<-1, touchPresetCustomId>
	}> touchPresetState;
	// manual size/alpha adjustment overwrites the saved custom preset values
	void saveCustomTouchPreset(int16_t size, int alpha)
	{
		touchPrevSize = size;
		touchPrevAlpha = alpha;
		touchPresetState = touchPresetCustomId;
	}
	bool showSimpleUI() const { return menuDetail == MenuDetail::Simple; }
	bool showDeveloperItems() const { return menuDetail == MenuDetail::Advanced; }
	ConditionalProperty<Config::Input::BLUETOOTH, bool, CFGKEY_SHOW_BLUETOOTH_SCAN,
	{
		.defaultValue = true, .mutableDefault = true
	}> showsBluetoothScan;
	Property<PixelFormatId, CFGKEY_IMAGE_EFFECT_PIXEL_FORMAT,
	{
		.defaultValue = PixelFormatId::Unset, .isValid = imageEffectPixelFormatIsValid
	}> imageEffectPixelFormat;
	Property<int8_t, CFGKEY_MENU_SCALE,
	{
		.defaultValue = 100, .isValid = optionMenuScaleIsValid
	}> menuScale;
	ConditionalProperty<Config::BASE_MULTI_WINDOW && Config::BASE_MULTI_SCREEN, bool, CFGKEY_SHOW_ON_2ND_SCREEN> showOnSecondScreen;
	Property<Gfx::TextureBufferMode, CFGKEY_TEXTURE_BUFFER_MODE> textureBufferMode;
	Property<Rotation, CFGKEY_CONTENT_ROTATION,
	{
		.defaultValue = Rotation::ANY
	}> contentRotation;
	Property<bool, CFGKEY_IDLE_DISPLAY_POWER_SAVE> idleDisplayPowerSave;
	Property<bool, CFGKEY_SHOW_HIDDEN_FILES> showHiddenFilesInPicker;
	Property<bool, CFGKEY_CONFIRM_OVERWRITE_STATE,
	{
		.defaultValue = true
	}> confirmOverwriteState;
	// Auto Backup on Close Content (Pro-only; the free package shows
	// the toggle but cannot turn it on, and a saved On is ignored
	// there, so the gate holds even if the config is carried over)
	Property<bool, CFGKEY_AUTO_BACKUP> autoBackup;
	Property<int8_t, CFGKEY_SAVE_STATE_SLOT,
	{
		.isValid = isValidWithMinMax<0, 9>
	}> saveStateSlot;
	Property<bool, CFGKEY_SYSTEM_ACTIONS_IS_DEFAULT_MENU,
	{
		.defaultValue = true
	}> systemActionsIsDefaultMenu;
	ConditionalProperty<Config::windowFocus, bool, CFGKEY_PAUSE_UNFOCUSED,
	{
		.defaultValue = true
	}> pauseUnfocused;
	ConditionalProperty<Config::envIsAndroid, bool, CFGKEY_SUSTAINED_PERFORMANCE_MODE> useSustainedPerformanceMode;
	ConditionalProperty<Config::Input::BLUETOOTH && Config::BASE_CAN_BACKGROUND_APP, bool, CFGKEY_KEEP_BLUETOOTH_ACTIVE> keepBluetoothActive;
	ConditionalProperty<Config::Input::DEVICE_HOTSWAP, bool, CFGKEY_NOTIFY_INPUT_DEVICE_CHANGE,
	{
		.defaultValue = true
	}> notifyOnInputDeviceChange;
	ConditionalMember<Config::multipleScreenFrameRates, double> overrideScreenFrameRate{};
	Property<FrameClockSource, CFGKEY_FRAME_CLOCK,
	{
		.defaultValue = FrameClockSource::Unset
	}> frameClockSource;
	ConditionalProperty<Config::cpuAffinity, CPUAffinityMode, CFGKEY_CPU_AFFINITY_MODE,
	{
		.defaultValue = CPUAffinityMode::Auto
	}> cpuAffinityMode;
	ConditionalMember<Config::envIsAndroid && Config::DEBUG_BUILD, bool> useNoopThread{};
	ConditionalProperty<Gfx::supportsPresentModes, Gfx::PresentMode, CFGKEY_RENDERER_PRESENT_MODE,
	{
		.defaultValue = Gfx::PresentMode::Auto
	}> presentMode;
	Property<bool, CFGKEY_BLANK_FRAME_INSERTION> allowBlankFrameInsertion;
	Property<bool, CFGKEY_SHOW_FRAME_TIMING_STATS> showFrameTimingStats;
	Property<OutputFrameRateMode, CFGKEY_OUTPUT_FRAME_RATE_MODE,
	{
		.defaultValue = OutputFrameRateMode::Auto
	}> outputFrameRateMode;
	Property<bool, CFGKEY_LOW_LATENCY_VIDEO,
	{
		.defaultValue = true
	}> lowLatencyVideo;

protected:
	struct ConfigParams
	{
		Gfx::DrawableConfig windowDrawableConf;
	};

	[[no_unique_address]] Data::PixmapWriter pixmapWriter;
	[[no_unique_address]] PerformanceHintManager perfHintManager;
	[[no_unique_address]] PerformanceHintSession perfHintSession;
	ConditionalMember<MOGA_INPUT, std::unique_ptr<Input::MogaManager>> mogaManagerPtr;
	ConditionalMember<Config::TRANSLUCENT_SYSTEM_UI, bool> layoutBehindSystemUI{};

	void onMainWindowCreated(ViewAttachParams, const Input::Event &);
	ConfigParams loadConfigFile(ApplicationContext);
	void saveConfigFile(ApplicationContext);
	void saveConfigFile(FileIO &);
	void initOptions(ApplicationContext);
	void applyRenderPixelFormat();
	FS::PathString sessionConfigPath();
	void loadSystemOptions();
	void saveSystemOptions();
	void saveSystemOptions(FileIO &);
	bool allWindowsAreFocused() const;
	void configureSecondaryScreens();
	void onFocusChange(bool in);
	void configureAppForEmulation(bool running);
};

// Global instance access if required by the emulated system, valid if EmuApp::needsGlobalInstance initialized to true
EmuApp& gApp();
ApplicationContext gAppContext();

}
