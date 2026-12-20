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

#include <emuframework/EmuAppHelper.hh>
#include <emuframework/TextHeadingMenuItem.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gui/TableView.hh>
#include <imagine/gui/MenuItem.hh>
#include <imagine/util/container/ArrayList.hh>
#endif

namespace EmuEx
{

using namespace IG;

class SystemActionsView : public TableView, public EmuAppHelper
{
public:
	SystemActionsView(ViewAttachParams attach, bool customMenu = false);
	void onShow() override;
	void loadStandardItems();
	void reloadStandardItems();
	int currentTouchPresetId();

	static constexpr int STANDARD_ITEMS = 21;
	static constexpr int MAX_SYSTEM_ITEMS = 6;

protected:
	TextMenuItem cheats;
	TextMenuItem reset;
	TextMenuItem autosaveSlot;
	TextMenuItem autosaveNow;
	TextMenuItem revertAutosave;
	TextMenuItem stateSlot;
	TextMenuItem inputOverrides;
	ConditionalMember<Config::envIsAndroid, TextMenuItem> addLauncherIcon;
	TextMenuItem screenshot;
	TextMenuItem resetSessionOptions;
	TextMenuItem close;
	TextHeadingMenuItem quickHeading;
	TextMenuItem quickOverlayItem[4];
	MultiChoiceMenuItem quickOverlay;
	StaticArrayList<TextMenuItem, 4> quickAspectItem;
	MultiChoiceMenuItem quickAspect;
	TextMenuItem quickOrientationItem[5];
	MultiChoiceMenuItem quickOrientation;
	TextMenuItem quickVolumeItem[5];
	MultiChoiceMenuItem quickVolume;
	TextMenuItem quickFastSpeedItem[5];
	MultiChoiceMenuItem quickFastSpeed;
	TextMenuItem quickRewindItem[3];
	MultiChoiceMenuItem quickRewind;
	TextMenuItem quickTouchControls;
	TextMenuItem quickTouchPresetItem[6];
	MultiChoiceMenuItem quickTouchPreset;
	StaticArrayList<MenuItem*, STANDARD_ITEMS + MAX_SYSTEM_ITEMS> item;
	int lastVisibilityKey{-1};
	int standardItemsStart{-1};
};

}
