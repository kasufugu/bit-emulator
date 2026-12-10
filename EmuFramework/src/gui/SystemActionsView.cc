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

static auto autoSaveName(EmuApp &app)
{
	return std::format("Autosave Slot ({})", app.autosaveManager.slotFullName());
}

struct TouchPresetDef { int16_t size; uint8_t alpha; };
// size in 1/100 mm, alpha as opacity (0-255)
static constexpr TouchPresetDef touchPresetDefs[]
{
	{850, 127},  // Standard: 8.5mm, 50%
	{1200, 127}, // Large: 12mm, 50%
	{650, 127},  // Compact: 6.5mm, 50%
	{850, 63},   // Subtle: 8.5mm, 25%
	{850, 229},  // Solid: 8.5mm, 90%
};
static constexpr int touchPresetCustomId = 5;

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
				app().postMessage("Save path isn't valid");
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
					if(app().touchPrevSize == 0)
						return;
					int16_t prevSize = app().touchPrevSize;
					int prevAlpha = app().touchPrevAlpha;
					app().touchPrevSize = vc.buttonSize();
					app().touchPrevAlpha = vc.buttonAlpha();
					vc.setButtonSize(prevSize);
					vc.setButtonAlpha(uint8_t(prevAlpha));
				}
				else
				{
					app().touchPrevSize = vc.buttonSize();
					app().touchPrevAlpha = vc.buttonAlpha();
					auto preset = touchPresetDefs[item.id];
					vc.setButtonSize(preset.size);
					vc.setButtonAlpha(preset.alpha);
				}
			}
		},
	}
{
	if(!customMenu)
	{
		loadStandardItems();
	}
	lastVisibilityKey = (app().simpleMenus ? 1 : 0) | (app().developerSettings ? 2 : 0);
}

void SystemActionsView::onShow()
{
	if(app().viewController().isShowingEmulation())
		return;
	TableView::onShow();
	int visibilityKey = (app().simpleMenus ? 1 : 0) | (app().developerSettings ? 2 : 0);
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
	auto &vc = app().defaultVController();
	for(int i = 0; i < (int)std::size(touchPresetDefs); i++)
	{
		if(vc.buttonSize() == touchPresetDefs[i].size && vc.buttonAlpha() == touchPresetDefs[i].alpha)
			return i;
	}
	return touchPresetCustomId;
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
	if(app().showSimpleUI())
	{
		item.emplace_back(&stateSlot);
		item.emplace_back(&revertAutosave);
		item.emplace_back(&quickHeading);
		item.emplace_back(&quickOverlay);
		item.emplace_back(&quickRewind);
		quickTouchPreset.setSelected(MenuId{currentTouchPresetId()}, *this);
		item.emplace_back(&quickTouchPreset);
		item.emplace_back(&quickTouchControls);
		item.emplace_back(&screenshot);
		item.emplace_back(&close);
		return;
	}
	item.emplace_back(&autosaveSlot);
	item.emplace_back(&revertAutosave);
	item.emplace_back(&autosaveNow);
	item.emplace_back(&stateSlot);
	item.emplace_back(&inputOverrides);
	if(used(addLauncherIcon))
		item.emplace_back(&addLauncherIcon);
	item.emplace_back(&screenshot);
	item.emplace_back(&resetSessionOptions);
	item.emplace_back(&close);
}

}
