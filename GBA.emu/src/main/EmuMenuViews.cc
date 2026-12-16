/*  This file is part of GBA.emu.

	GBA.emu is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	GBA.emu is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with GBA.emu.  If not, see <http://www.gnu.org/licenses/> */

#include "GBASys.hh"
#include <core/gba/gba.h>
#include <core/gba/gbaRtc.h>
#include <core/gba/gbaSound.h>
import system;
import emuex;
import imagine;
import std;

namespace EmuEx
{

using namespace IG;
using MainAppHelper = EmuAppHelperBase<MainApp>;

class ConsoleOptionView : public TableView, public MainAppHelper
{
	TextMenuItem biosItems[3]
	{
		{"Auto", attachParams(), {.id = AutoTristate::Auto}},
		{"Off",  attachParams(), {.id = AutoTristate::Off}},
		{"On",   attachParams(), {.id = AutoTristate::On}},
	};

	MultiChoiceMenuItem bios
	{
		"Use BIOS", attachParams(),
		MenuId{system().useBios.value()},
		biosItems,
		{
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				system().sessionOptionSet();
				system().useBios = AutoTristate(item.id.val);
				app().promptSystemReloadDueToSetOption(attachParams(), e);
			}
		}
	};

	TextMenuItem rtcItem[3]
	{
		{"Auto", attachParams(), {.id = RtcMode::AUTO}},
		{"Off",  attachParams(), {.id = RtcMode::OFF}},
		{"On",   attachParams(), {.id = RtcMode::ON}},
	};

	MultiChoiceMenuItem rtc
	{
		"RTC Emulation", attachParams(),
		MenuId{system().optionRtcEmulation.value()},
		rtcItem,
		{
			.onSetDisplayString = [](auto idx, Gfx::Text& t)
			{
				if(idx == 0)
				{
					t.resetString(rtcIsEnabled() ? "On" : "Off");
					return true;
				}
				return false;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				system().sessionOptionSet();
				system().setRTC(system().optionRtcEmulation = RtcMode(item.id.val));
			}
		}
	};

	TextMenuItem saveTypeItem[7]
	{
		{"Auto",            attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_AUTO)}},
		{"EEPROM",          attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_EEPROM)}},
		{"SRAM",            attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_SRAM)}},
		{"Flash (64K)",     attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_FLASH, SIZE_FLASH512)}},
		{"Flash (128K)",    attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_FLASH, SIZE_FLASH1M)}},
		{"EEPROM + Sensor", attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_EEPROM_SENSOR)}},
		{"None",            attachParams(), {.id = packSaveTypeOverride(GBA_SAVE_NONE)}},
	};

	MultiChoiceMenuItem saveType
	{
		"Save Type", attachParams(),
		MenuId{system().optionSaveTypeOverride},
		saveTypeItem,
		{
			.onSetDisplayString = [this](auto idx, Gfx::Text &t)
			{
				if(idx == 0)
				{
					t.resetString(saveTypeStr(system().detectedSaveType, system().detectedSaveSize));
					return true;
				}
				return false;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item, const Input::Event &e)
			{
				if(system().optionSaveTypeOverride == (uint32_t)item.id)
					return true;
				static auto setSaveTypeOption = [](GbaApp &app, uint32_t optVal, ViewAttachParams attach, const Input::Event &e)
				{
					app.system().sessionOptionSet();
					app.system().optionSaveTypeOverride = optVal;
					app.promptSystemReloadDueToSetOption(attach, e);
				};
				if(saveMemoryHasContent())
				{
					pushAndShowModal(makeView<YesNoAlertView>("Really change save type? Existing data in .sav file may be lost so please make a backup before proceeding.",
						YesNoAlertView::Delegates
						{
							.onYes = [this, optVal = item.id](const Input::Event &e)
							{
								setSaveTypeOption(app(), optVal, attachParams(), e);
							}
						}), e);
					return false;
				}
				else
				{
					setSaveTypeOption(app(), item.id, attachParams(), e);
					return true;
				}
			}
		}
	};

	#ifdef IG_CONFIG_SENSORS
	TextMenuItem hardwareSensorItem[5]
	{
		{"Auto",          attachParams(), {.id = GbaSensorType::Auto}},
		{"None",          attachParams(), {.id = GbaSensorType::None}},
		{"Accelerometer", attachParams(), {.id = GbaSensorType::Accelerometer}},
		{"Gyroscope",     attachParams(), {.id = GbaSensorType::Gyroscope}},
		{"Light",         attachParams(), {.id = GbaSensorType::Light}},
	};

	MultiChoiceMenuItem hardwareSensor
	{
		"Hardware Sensor", attachParams(),
		MenuId{system().sensorType},
		hardwareSensorItem,
		{
			.onSetDisplayString = [this](auto idx, Gfx::Text &t)
			{
				if(idx == 0)
				{
					t.resetString(enumName(system().detectedSensorType));
					return true;
				}
				return false;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				system().setSensorType(GbaSensorType(item.id.val));
			}
		},
	};
	#endif

	std::array<MenuItem*, Config::SENSORS ? 4 : 3> menuItem
	{
		&bios,
		&rtc
		, &saveType
		#ifdef IG_CONFIG_SENSORS
		, &hardwareSensor
		#endif
	};

public:
	ConsoleOptionView(ViewAttachParams attach):
		TableView
		{
			"Console Options",
			attach,
			menuItem
		} {}
};

class CustomSystemActionsView : public SystemActionsView
{
	TextMenuItem options
	{
		"Console Options", attachParams(),
		[this](TextMenuItem &, View &, Input::Event e)
		{
			if(system().hasContent())
			{
				pushAndShow(makeView<ConsoleOptionView>(), e);
			}
		}
	};

public:
	CustomSystemActionsView(ViewAttachParams attach): SystemActionsView{attach, true}
	{
		item.emplace_back(&options);
		loadStandardItems();
	}
};

class CustomAudioOptionView : public AudioOptionView, public MainAppHelper
{
	using MainAppHelper::system;
	using MainAppHelper::app;

	TextHeadingMenuItem mixer{"Mixer", attachParams()};

	using VolumeChoiceItemArr = std::array<TextMenuItem, 3>;

	VolumeChoiceItemArr volumeLevelChoiceItems(bool gbVol)
	{
		return
		{
			TextMenuItem
			{
				"Default", attachParams(),
				[gbVol]() { soundSetVolume(gGba, 1.f, gbVol); },
				{.id = 100}
			},
			TextMenuItem
			{
				"Off", attachParams(),
				[gbVol]() { soundSetVolume(gGba, 0, gbVol); },
				{.id = 0}
			},
			TextMenuItem
			{
				"Custom Value", attachParams(),
				[this, gbVol](Input::Event e)
				{
					pushAndShowNewCollectValueRangeInputView<int, 0, 100>(attachParams(), e, "Input 0 to 100", "",
						[this, gbVol](CollectTextInputView&, auto val)
						{
							soundSetVolume(gGba, val / 100.f, gbVol);
							size_t idx = gbVol ? 1 : 0;
							volumeLevel[idx].setSelected(MenuId{val}, *this);
							dismissPrevious();
							return true;
						});
					return false;
				}, {.id = defaultMenuId}
			}
		};
	}

	std::array<VolumeChoiceItemArr, 2> volumeLevelItem
	{
		volumeLevelChoiceItems(false),
		volumeLevelChoiceItems(true),
	};

	MultiChoiceMenuItem volumeLevelMenuItem(bool gbVol)
	{
		return
		{
			gbVol ? "GB APU Volume" : "PCM Volume", attachParams(),
			MenuId{soundVolumeAsInt(gGba, gbVol)},
			volumeLevelItem[gbVol ? 1 : 0],
			{
				.onSetDisplayString = [gbVol](auto idx, Gfx::Text& t)
				{
					t.resetString(std::format("{}%", soundVolumeAsInt(gGba, gbVol)));
					return true;
				}
			},
		};
	}

	std::array<MultiChoiceMenuItem, 2> volumeLevel
	{
		volumeLevelMenuItem(false),
		volumeLevelMenuItem(true),
	};

	BoolMenuItem channelEnableItem(auto &&name, int mask)
	{
		return
		{
			IG_forward(name), attachParams(),
			bool(soundGetEnable(gGba) & mask),
			[this, mask](BoolMenuItem &item)
			{
				soundSetEnable(gGba, setOrClearBits(soundGetEnable(gGba), mask, item.flipBoolValue(*this)));
			}
		};
	}

	std::array<BoolMenuItem, 6> channelEnable
	{
		channelEnableItem("PCM #1", 0x100),
		channelEnableItem("PCM #2", 0x200),
		channelEnableItem("Pulse #1", 0x1),
		channelEnableItem("Pulse #2", 0x2),
		channelEnableItem("Wave", 0x4),
		channelEnableItem("Noise", 0x8),
	};

	std::array<TextMenuItem, 2> filteringLevelItem
	{
		TextMenuItem
		{
			"Default", attachParams(),
			[]() { soundSetFiltering(gGba, .5f); },
			{.id = 50}
		},
		TextMenuItem
		{
			"Custom Value", attachParams(),
			[this](Input::Event e)
			{
				pushAndShowNewCollectValueRangeInputView<int, 0, 100>(attachParams(), e, "Input 0 to 100", "",
					[this](CollectTextInputView&, auto val)
					{
						soundSetFiltering(gGba, val / 100.f);
						filteringLevel.setSelected(MenuId{val}, *this);
						dismissPrevious();
						return true;
					});
				return false;
			}, {.id = defaultMenuId}
		}
	};

	MultiChoiceMenuItem filteringLevel
	{
		"Filtering Level", attachParams(),
		MenuId{soundFilteringAsInt(gGba)},
		filteringLevelItem,
		{
			.onSetDisplayString = [](auto, Gfx::Text& t)
			{
				t.resetString(std::format("{}%", soundFilteringAsInt(gGba)));
				return true;
			}
		},
	};

	BoolMenuItem filtering
	{
		"Filtering", attachParams(),
		soundGetInterpolation(gGba),
		[this](BoolMenuItem &item)
		{
			soundSetInterpolation(gGba, item.flipBoolValue(*this));
		}
	};

public:
	CustomAudioOptionView(ViewAttachParams attach, EmuAudio& audio): AudioOptionView{attach, audio, true}
	{
		loadStockItems();
		item.emplace_back(&filtering);
		item.emplace_back(&filteringLevel);
		item.emplace_back(&mixer);
		item.emplace_back(&volumeLevel[0]);
		item.emplace_back(&channelEnable[0]);
		item.emplace_back(&channelEnable[1]);
		item.emplace_back(&volumeLevel[1]);
		item.emplace_back(&channelEnable[2]);
		item.emplace_back(&channelEnable[3]);
		item.emplace_back(&channelEnable[4]);
		item.emplace_back(&channelEnable[5]);
	}
};

class CustomSystemOptionView : public SystemOptionView, public MainAppHelper
{
	using MainAppHelper::system;
	using MainAppHelper::app;

	BoolMenuItem bios
	{
		"Default Use BIOS", attachParams(),
		system().defaultUseBios,
		[this](BoolMenuItem &item)
		{
			system().defaultUseBios = item.flipBoolValue(*this);
		}
	};

	#ifdef IG_CONFIG_SENSORS
	TextMenuItem lightSensorScaleItem[5]
	{
		{"Darkness",      attachParams(), {.id = 0}},
		{"Indoor Light",  attachParams(), {.id = 100}},
		{"Overcast Day",  attachParams(), {.id = 1000}},
		{"Sunny Day",     attachParams(), {.id = 10000}},
		{"Custom Value",  attachParams(),
			[this](Input::Event e)
			{
				pushAndShowNewCollectValueRangeInputView<int, 0, 50000>(attachParams(), e, "Input 0 to 50000", "",
					[this](CollectTextInputView&, auto val)
					{
						system().lightSensorScaleLux = val;
						lightSensorScale.setSelected(MenuId{val}, *this);
						dismissPrevious();
						return true;
					});
				return false;
			}, {.id = defaultMenuId}
		}
	};

	MultiChoiceMenuItem lightSensorScale
	{
		"Light Sensor Scale", attachParams(),
		MenuId{system().lightSensorScaleLux},
		lightSensorScaleItem,
		{
			.onSetDisplayString = [this](auto idx, Gfx::Text &t)
			{
				t.resetString(std::format("{} lux", (int)system().lightSensorScaleLux));
				return true;
			},
			.defaultItemOnSelect = [this](TextMenuItem &item)
			{
				system().lightSensorScaleLux = item.id;
			}
		},
	};
	#endif

public:
	CustomSystemOptionView(ViewAttachParams attach): SystemOptionView{attach, true}
	{
		loadStockItems();
		item.emplace_back(&bios);
		#ifdef IG_CONFIG_SENSORS
		item.emplace_back(&lightSensorScale);
		#endif
	}
};

class CustomFilePathOptionView : public FilePathOptionView, public MainAppHelper
{
	using MainAppHelper::system;
	using MainAppHelper::app;

	TextMenuItem cheatsPath
	{
		cheatsMenuName(appContext(), system().cheatsDir), attachParams(),
		[this](const Input::Event &e)
		{
			pushAndShow(makeViewWithName<UserPathSelectView>("Cheats", system().userPath(system().cheatsDir),
				[this](CStringView path)
				{
					GbaSystem::log.info("set cheats path:{}", path);
					system().cheatsDir = path;
					cheatsPath.compile(cheatsMenuName(appContext(), path));
				}), e);
		}
	};

	TextMenuItem patchesPath
	{
		patchesMenuName(appContext(), system().patchesDir), attachParams(),
		[this](const Input::Event &e)
		{
			pushAndShow(makeViewWithName<UserPathSelectView>("Patches", system().userPath(system().patchesDir),
				[this](CStringView path)
				{
					GbaSystem::log.info("set patches path:{}", path);
					system().patchesDir = path;
					patchesPath.compile(patchesMenuName(appContext(), path));
				}), e);
		}
	};

	TextMenuItem biosPath
	{
		biosMenuEntryStr(system().biosPath), attachParams(),
		[this](Input::Event e)
		{
			pushAndShow(makeViewWithName<DataFileSelectView<>>("BIOS",
				app().validSearchPath(FS::dirnameUri(system().biosPath)),
				[this](CStringView path, FS::file_type type)
				{
					system().biosPath = path;
					GbaSystem::log.info("set BIOS:{}", system().biosPath);
					biosPath.compile(biosMenuEntryStr(path));
					return true;
				}, hasBiosExtension), e);
		}
	};

	std::string biosMenuEntryStr(std::string_view path) const
	{
		return std::format("BIOS: {}", appContext().fileUriDisplayName(path));
	}

	static bool hasBiosExtension(std::string_view name)
	{
		return endsWithAnyCaseless(name, ".bin", ".rom");
	}

public:
	CustomFilePathOptionView(ViewAttachParams attach): FilePathOptionView{attach, true}
	{
		loadPathItems();
		item.emplace_back(&cheatsPath);
		item.emplace_back(&patchesPath);
		item.emplace_back(&biosPath);
		loadBackupItems();
	}
};

static auto cheatInputString(bool isGSv3)
{
	return isGSv3 ? "Input xxxxxxxx yyyyyyyy" : "Input xxxxxxxx yyyyyyyy (GS) or xxxxxxxx yyyy (AR)";
}

class EditCheatView : public BaseEditCheatView
{
public:
	EditCheatView(ViewAttachParams attach, Cheat& cheat, BaseEditCheatsView& editCheatsView):
		BaseEditCheatView
		{
			"Edit Cheat",
			attach,
			cheat,
			editCheatsView
		},
		addGS12CBCode
		{
			"Add Another GS v1-2/CB Code", attach,
			[this](const Input::Event& e) { addNewCheatCode(cheatInputString(false), e, 0); }
		},
		addGS3Code
		{
			"Add Another GS v3 Code", attach,
			[this](const Input::Event& e) { addNewCheatCode(cheatInputString(true), e, 1); }
		}
	{
		loadItems();
	}

	void loadItems()
	{
		codes.clear();
		system().forEachCheatCode(*cheatPtr, [this](CheatCode& c, std::string_view code)
		{
			codes.emplace_back("Code", c.codestring, attachParams(), [this, &c](const Input::Event& e)
			{
				pushAndShowModal(makeView<YesNoAlertView>("Really delete this code?",
					YesNoAlertView::Delegates{.onYes = [this, &c]{ removeCheatCode(c); }}), e);
			});
			return true;
		});
		items.clear();
		items.emplace_back(&name);
		for(auto& c: codes)
		{
			items.emplace_back(&c);
		}
		items.emplace_back(&addGS12CBCode);
		items.emplace_back(&addGS3Code);
		items.emplace_back(&remove);
	}

private:
	TextMenuItem addGS12CBCode, addGS3Code;
};

class EditCheatsView : public BaseEditCheatsView
{
public:
	EditCheatsView(ViewAttachParams attach, CheatsView& cheatsView):
		BaseEditCheatsView
		{
			attach,
			cheatsView,
			[this](ItemMessage msg) -> ItemReply
			{
				return msg.visit(overloaded
				{
					[&](const ItemsMessage &m) -> ItemReply { return 2 + cheats.size(); },
					[&](const GetItemMessage &m) -> ItemReply
					{
						switch(m.idx)
						{
							case 0: return &addGS12CBCode;
							case 1: return &addGS3Code;
							default: return &cheats[m.idx - 2];
						}
					},
				});
			}
		},
		addGS12CBCode
		{
			"Add Game Shark v1-2/Code Breaker Code", attach,
			[this](const Input::Event& e) { addNewCheat(cheatInputString(false), e, 0); }
		},
		addGS3Code
		{
			"Add Game Shark v3 Code", attach,
			[this](const Input::Event& e) { addNewCheat(cheatInputString(true), e, 1); }
		} {}

private:
		TextMenuItem addGS12CBCode, addGS3Code;
};

std::unique_ptr<View> EmuApp::makeCustomView(ViewAttachParams attach, ViewID id)
{
	switch(id)
	{
		case ViewID::SYSTEM_ACTIONS: return std::make_unique<CustomSystemActionsView>(attach);
		case ViewID::SYSTEM_OPTIONS: return std::make_unique<CustomSystemOptionView>(attach);
		case ViewID::AUDIO_OPTIONS: return std::make_unique<CustomAudioOptionView>(attach, audio);
		case ViewID::FILE_PATH_OPTIONS: return std::make_unique<CustomFilePathOptionView>(attach);
		default: return nullptr;
	}
}

std::unique_ptr<View> AppMeta::makeEditCheatsView(ViewAttachParams attach, CheatsView& view) { return std::make_unique<EditCheatsView>(attach, view); }
std::unique_ptr<View> AppMeta::makeEditCheatView(ViewAttachParams attach, Cheat& c, BaseEditCheatsView& baseView) { return std::make_unique<EditCheatView>(attach, c, baseView); }

}
