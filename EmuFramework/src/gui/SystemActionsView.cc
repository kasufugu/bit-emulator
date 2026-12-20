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

#include <emuframework/SystemActionsView.hh>
#include "InputOverridesView.hh"
#include "AutosaveSlotView.hh"
#include "ResetAlertView.hh"
#include <emuframework/EmuApp.hh>
#include <emuframework/EmuVideo.hh>
#include <emuframework/TouchConfigView.hh>
#include <emuframework/Cheats.hh>
#include <emuframework/StateSlotView.hh>
import imagine;

namespace EmuEx
{

constexpr SystemLogger log{"SystemActionsView"};

static constexpr bool USE_MOBILE_ORIENTATION_NAMES = Config::envIsAndroid || Config::envIsIOS;
static const char *landscapeName = USE_MOBILE_ORIENTATION_NAMES ? "Landscape" : "90° Left";
static const char *landscape2Name = USE_MOBILE_ORIENTATION_NAMES ? "Landscape 2" : "90° Right";
static const char *portraitName = USE_MOBILE_ORIENTATION_NAMES ? "Portrait" : "Standard";
static const char *portrait2Name = USE_MOBILE_ORIENTATION_NAMES ? "Portrait 2" : "Upside Down";

static auto autoSaveName(EmuApp &app)
{
	return std::format("Autosave Slot ({})", app.autosaveManager.slotFullName());
}

struct TouchPresetDef { int16_t size; uint8_t alpha; };
// size in 1/100 mm, alpha as opacity (0-255)
static constexpr TouchPresetDef touchPresetDefs[]
{
	{850, 127},  // Standard: 8.5mm, 50%
	{1050, 127}, // Large: 10.5mm, 50% (was 12mm; overlapped on many-button systems)
	{650, 127},  // Compact: 6.5mm, 50%
	{850, 63},   // Subtle: 8.5mm, 25%
	{850, 229},  // Solid: 8.5mm, 90%
};

static std::string saveAutosaveName(EmuApp &app)
{
	auto &autosaveManager = app.autosaveManager;
	if(!autosaveManager.timerFrequency().count())
		return "Save Autosave State";
	return std::format("Save Autosave State (Timer In {:%M:%S})",
		duration_cast<Seconds>(autosaveManager.saveTimer.nextFireDuration()));
}

SystemActionsView::SystemActionsView(ViewAttachParams attach, bool customMenu):
	TableView{"System Actions", attach, item},
	cheats
	{
		"Cheats", attach,
		[this](const Input::Event &e)
		{
			if(system().hasContent())
			{
				pushAndShow(makeView<CheatsView>(), e);
			}
		}
	},
	reset
	{
		"Reset", attach,
		[this](const Input::Event &e)
		{
			if(!system().hasContent())
				return;
			pushAndShowModal(resetAlertView(attachParams(), app()), e);
		}
	},
	autosaveSlot
	{
		autoSaveName(app()), attach,
		[this](const Input::Event &e) { pushAndShow(makeView<AutosaveSlotView>(), e); }
	},
	autosaveNow
	{
		saveAutosaveName(app()), attach,
		[this](TextMenuItem &item, const Input::Event &e)
		{
			if(!item.active())
				return;
			pushAndShowModal(makeView<YesNoAlertView>("Really save state?",
				YesNoAlertView::Delegates
				{
					.onYes = [this]
					{
						if(app().autosaveManager.save(AutosaveActionSource::Manual))
							app().showEmulation();
					}
				}), e);
		}
	},
	revertAutosave
	{
		"Load Autosave State", attach,
		[this](TextMenuItem &item, const Input::Event &e)
		{
			if(!item.active())
				return;
			auto saveTime = app().autosaveManager.stateTimeAsString();
			if(saveTime.empty())
			{
				app().postMessage("No saved state");
				return;
			}
			pushAndShowModal(makeView<YesNoAlertView>(std::format("Really load state from: {}?", saveTime),
				YesNoAlertView::Delegates
				{
					.onYes = [this]
					{
						if(app().autosaveManager.load(AutosaveActionSource::Manual))
							app().showEmulation();
					}
				}), e);
		}
	},
	stateSlot
	{
		"Manual Save States", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<StateSlotView>(), e);
		}
	},
	inputOverrides
	{
		"Input Overrides", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<InputOverridesView>(app().inputManager), e);
		}
	},
	addLauncherIcon
	{
		"Add Content Shortcut To Launcher", attach,
		[this](const Input::Event &e)
		{
			if(!system().hasContent())
				return;
			if(system().contentDirectory().empty())
			{
				// shortcuts to bundled games not yet supported
				return;
			}
			pushAndShowNewCollectValueInputView<const char*>(attachParams(), e, "Shortcut Name", system().contentDisplayName(),
				[this](CollectTextInputView &, auto str)
				{
					appContext().addLauncherIcon(str, system().contentLocation());
					app().postMessage(2, false, std::format("Added shortcut:\n{}", str));
					return true;
				});
		}
	},
	screenshot
	{
		"Screenshot Next Frame", attach,
		[this](const Input::Event &e)
		{
			if(!system().hasContent())
				return;
			auto pathName = appContext().fileUriDisplayName(app().screenshotDirectory());
			if(pathName.empty())
			{
				app().postErrorMessage("Screenshot path isn't valid");
				return;
			}
			pushAndShowModal(makeView<YesNoAlertView>(std::format("Save screenshot to folder {}?", pathName),
				YesNoAlertView::Delegates
				{
					.onYes = [this]
					{
						app().video.takeGameScreenshot();
						system().runFrame({}, &app().video, nullptr);
					}
				}), e);
		}
	},
	resetSessionOptions
	{
		"Reset Saved Options", attach,
		[this](const Input::Event &e)
		{
			if(!app().hasSavedSessionOptions())
				return;
			pushAndShowModal(makeView<YesNoAlertView>(
				"Reset saved options for the currently running system to defaults? Some options only take effect next time the system loads.",
				YesNoAlertView::Delegates
				{
					.onYes = [this]
					{
						resetSessionOptions.setActive(false);
						app().deleteSessionOptions();
					}
				}), e);
		}
	},
	close
	{
		"Close Content", attach,
		[this](const Input::Event &e)
		{
			pushAndShowModal(app().makeCloseContentView(), e);
		}
	},
	quickHeading{"Quick Settings", attach},
	quickOverlayItem
	{
		{"Off",       attach, {.id = 0}},
		{"Scanlines", attach, {.id = ImageOverlayId::SCANLINES}},
		{"CRT Mask",  attach, {.id = ImageOverlayId::CRT_MASK}},
		{"LCD Grid",  attach, {.id = ImageOverlayId::LCD}}
	},
	quickOverlay
	{
		"Video Effect", attach,
		MenuId{app().videoLayer.overlayEffectId()},
		quickOverlayItem,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				app().videoLayer.setOverlay(ImageOverlayId(item.id.val));
				app().viewController().postDrawToEmuWindows();
			}
		},
	},
	quickAspectItem
	{
		[&]()
		{
			StaticArrayList<TextMenuItem, 4> aspectItems;
			aspectItems.emplace_back(AppMeta::aspectRatioInfo.name, attach, MenuItem::Config{.id = std::bit_cast<MenuId>(AppMeta::aspectRatioInfo.aspect.ratio<float>())});
			aspectItems.emplace_back("1:1", attach, MenuItem::Config{.id = std::bit_cast<MenuId>(1.f)});
			if(AppMeta::hasRectangularPixels)
			{
				aspectItems.emplace_back("Square Pixels", attach, MenuItem::Config{.id = std::bit_cast<MenuId>(-1.f)});
			}
			aspectItems.emplace_back("Fill Display", attach, MenuItem::Config{.id = 0});
			return aspectItems;
		}()
	},
	quickAspect
	{
		"Aspect Ratio", attach,
		std::bit_cast<MenuId>(app().videoAspectRatio()),
		quickAspectItem,
		{
			.onSetDisplayString = [this](auto idx, Gfx::Text &t)
			{
				if(idx < quickAspectItem.size())
					return false;
				// custom ratio set from Video Options
				t.resetString(std::format("{:g}", app().videoAspectRatio()));
				return true;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				app().setVideoAspectRatio(std::bit_cast<float>(item.id));
			}
		},
	},
	quickOrientationItem
	{
		{"Auto",         attach, {.id = Orientations{}}},
		{landscapeName,  attach, {.id = Orientations{.landscapeRight = 1}}},
		{landscape2Name, attach, {.id = Orientations{.landscapeLeft = 1}}},
		{portraitName,   attach, {.id = Orientations{.portrait = 1}}},
		{portrait2Name,  attach, {.id = Orientations{.portraitUpsideDown = 1}}},
	},
	quickOrientation
	{
		"Orientation", attach,
		MenuId{uint8_t(app().emuOrientation.value())},
		quickOrientationItem,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item) { app().setEmuOrientation(std::bit_cast<Orientations>(uint8_t(item.id))); }
		},
	},
	quickVolumeItem
	{
		{"100%", attach, {.id = 100}},
		{"75%",  attach, {.id = 75}},
		{"50%",  attach, {.id = 50}},
		{"25%",  attach, {.id = 25}},
		{"0%",   attach, {.id = 0}},
	},
	quickVolume
	{
		"Volume", attach,
		MenuId{app().audio.maxVolume()},
		quickVolumeItem,
		{
			.onSetDisplayString = [this](auto, Gfx::Text& t)
			{
				t.resetString(std::format("{}%", app().audio.maxVolume()));
				return true;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item) { app().audio.setMaxVolume(item.id); }
		},
	},
	quickFastSpeedItem
	{
		{"1.5x",  attach, {.id = 150}},
		{"2x",    attach, {.id = 200}},
		{"4x",    attach, {.id = 400}},
		{"8x",    attach, {.id = 800}},
		{"16x",   attach, {.id = 1600}},
	},
	quickFastSpeed
	{
		"Fast-forward Speed", attach,
		MenuId{app().altSpeed(AltSpeedMode::fast)},
		quickFastSpeedItem,
		{
			.onSetDisplayString = [this](auto, Gfx::Text& t)
			{
				t.resetString(std::format("{:g}x", app().altSpeedAsDouble(AltSpeedMode::fast)));
				return true;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item) { app().setAltSpeed(AltSpeedMode::fast, item.id); }
		},
	},
	quickRewindItem
	{
		{"Off",       attach, {.id = 0}},
		{"15 States", attach, {.id = 15}},
		{"30 States", attach, {.id = 30}}
	},
	quickRewind
	{
		"Rewind", attach,
		MenuId{app().rewindManager.maxStates},
		quickRewindItem,
		{
			.onSetDisplayString = [this](auto, Gfx::Text& t)
			{
				t.resetString(app().rewindManager.maxStates ? std::format("{} States", app().rewindManager.maxStates) : std::string{"Off"});
				return true;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				app().rewindManager.updateMaxStates(item.id);
				app().defaultVController().updateEnabledUIButtons();
			}
		},
	},
	quickTouchControls
	{
		"On-screen Controls", attach,
		[this](const Input::Event &e)
		{
			pushAndShow(makeView<TouchConfigView>(app().defaultVController()), e);
		}
	},
	quickTouchPresetItem
	{
		{"Standard", attach, {.id = 0}},
		{"Large",    attach, {.id = 1}},
		{"Compact",  attach, {.id = 2}},
		{"Subtle",   attach, {.id = 3}},
		{"Solid",    attach, {.id = 4}},
		{"Custom",   attach, {.id = touchPresetCustomId}}
	},
	quickTouchPreset
	{
		"Touch Buttons", attach,
		MenuId{touchPresetCustomId},
		quickTouchPresetItem,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				auto &vc = app().defaultVController();
				if(item.id == touchPresetCustomId)
				{
					// apply the saved custom values without swapping, so
					// selecting Custom while already custom changes nothing
					if(app().touchPrevSize != 0)
					{
						vc.setButtonSize(app().touchPrevSize);
						if(app().touchPrevAlpha >= 0)
							vc.setButtonAlpha(uint8_t(app().touchPrevAlpha));
					}
				}
				else
				{
					// presets never overwrite the saved custom values
					auto preset = touchPresetDefs[item.id];
					vc.setButtonSize(preset.size);
					vc.setButtonAlpha(preset.alpha);
				}
				app().touchPresetState = item.id;
			}
		},
	}
{
	if(!customMenu)
	{
		loadStandardItems();
	}
	lastVisibilityKey = int(app().menuDetail.value());
}

void SystemActionsView::onShow()
{
	if(app().viewController().isShowingEmulation())
		return;
	TableView::onShow();
	int visibilityKey = int(app().menuDetail.value());
	if(visibilityKey != lastVisibilityKey)
	{
		lastVisibilityKey = visibilityKey;
		reloadStandardItems();
		place();
	}
	log.info("refreshing action menu state");
	assume(system().hasContent());
	autosaveSlot.compile(autoSaveName(app()));
	autosaveNow.compile(saveAutosaveName(app()));
	autosaveNow.setActive(app().autosaveManager.slotName() != noAutosaveName);
	revertAutosave.setActive(app().autosaveManager.slotName() != noAutosaveName);
	resetSessionOptions.setActive(app().hasSavedSessionOptions());
	// reflect manual adjustments made in On-screen Controls since last show
	quickTouchPreset.setSelected(MenuId{currentTouchPresetId()}, *this);
}

void SystemActionsView::reloadStandardItems()
{
	if(standardItemsStart < 0)
		return;
	while(std::ssize(item) > standardItemsStart)
		item.pop_back();
	loadStandardItems();
}

int SystemActionsView::currentTouchPresetId()
{
	// state follows the last action, not value matching: manually adjusted
	// values that happen to equal a preset still show as Custom
	if(app().touchPresetState >= 0)
		return app().touchPresetState;
	// first run after upgrade: derive the initial state from current values
	auto &vc = app().defaultVController();
	int id = touchPresetCustomId;
	for(int i = 0; i < (int)std::size(touchPresetDefs); i++)
	{
		if(vc.buttonSize() == touchPresetDefs[i].size && vc.buttonAlpha() == touchPresetDefs[i].alpha)
		{
			id = i;
			break;
		}
	}
	app().touchPresetState = id;
	return id;
}

void SystemActionsView::loadStandardItems()
{
	if(standardItemsStart < 0)
		standardItemsStart = std::ssize(item);
	if(AppMeta::hasCheats)
	{
		item.emplace_back(&cheats);
	}
	item.emplace_back(&reset);
	if(!app().showSimpleUI())
	{
		item.emplace_back(&autosaveSlot);
	}
	item.emplace_back(&stateSlot);
	item.emplace_back(&revertAutosave);
	if(!app().showSimpleUI())
	{
		item.emplace_back(&autosaveNow);
		item.emplace_back(&inputOverrides);
	}
	if(used(addLauncherIcon))
		item.emplace_back(&addLauncherIcon);
	item.emplace_back(&quickHeading);
	item.emplace_back(&quickOverlay);
	item.emplace_back(&quickAspect);
	item.emplace_back(&quickOrientation);
	item.emplace_back(&quickVolume);
	item.emplace_back(&quickFastSpeed);
	item.emplace_back(&quickRewind);
	quickTouchPreset.setSelected(MenuId{currentTouchPresetId()}, *this);
	item.emplace_back(&quickTouchPreset);
	item.emplace_back(&quickTouchControls);
	item.emplace_back(&screenshot);
	if(!app().showSimpleUI())
	{
		item.emplace_back(&resetSessionOptions);
	}
	item.emplace_back(&close);
}

}
