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
#include <emuframework/EmuSystem.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gui/TableView.hh>
#include <imagine/gui/MenuItem.hh>
#endif

namespace EmuEx
{

using namespace IG;

class FrameTimingView : public TableView, public EmuAppHelper
{
public:
	FrameTimingView(ViewAttachParams attach);
	void loadStockItems();

protected:
	static constexpr size_t maxFrameClockItems = 4;
	TextMenuItem frameIntervalItem[5];
	MultiChoiceMenuItem frameInterval;
	TextMenuItem frameRateItems[3];
	VideoSystem activeVideoSystem{};
	MultiChoiceMenuItem frameRate;
	MultiChoiceMenuItem frameRatePAL;
	BoolMenuItem frameTimingStats;
	BoolMenuItem lowLatencyVideo;
	StaticArrayList<TextMenuItem, maxFrameClockItems> frameClockItems;
	MultiChoiceMenuItem frameClock;
	TextMenuItem outputRateModeItems[3];
	MultiChoiceMenuItem outputRateMode;
	ConditionalMember<Gfx::supportsPresentModes, TextMenuItem> presentModeItems[3];
	ConditionalMember<Gfx::supportsPresentModes, MultiChoiceMenuItem> presentMode;
	ConditionalMember<Config::multipleScreenFrameRates, std::vector<TextMenuItem>> screenFrameRateItems;
	ConditionalMember<Config::multipleScreenFrameRates, MultiChoiceMenuItem> screenFrameRate;
	BoolMenuItem blankFrameInsertion;
	TextHeadingMenuItem advancedHeading;
	StaticArrayList<MenuItem*, 11> item;

	bool onFrameRateChange(VideoSystem, SteadyClockDuration);
};

}
