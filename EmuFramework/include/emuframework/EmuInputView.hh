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
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gui/View.hh>
#endif

namespace EmuEx
{

using namespace IG;
class VController;
class EmuApp;
class EmuVideoLayer;
class EmuViewController;

class EmuInputView : public View, public EmuAppHelper
{
public:
	EmuInputView();
	EmuInputView(ViewAttachParams attach, VController &vCtrl, EmuVideoLayer &videoLayer);
	void place() final;
	void draw(Gfx::RendererCommands &__restrict__, ViewDrawParams p = {}) const final;
	bool inputEvent(const Input::Event&, ViewInputEventParams p = {}) final;
	// Clears held input. Only when returning from the menu
	// (keepLatchedAltSpeed) is a toggled alt speed mode kept and
	// re-applied so fast-forward survives opening the menu; regaining
	// focus or returning from the background clears it so emulation
	// resumes at normal speed. A held alt speed key is never kept.
	void resetInput(bool keepLatchedAltSpeed = false);
	// Clears any alt speed mode including a toggled one (content closed).
	void clearAltSpeedMode();
	bool toggleAltSpeedMode(AltSpeedMode);
	bool setAltSpeedMode(AltSpeedMode, bool on);
	VController *activeVController() const { return vController; }
	void setSystemGestureExclusion(bool on);
	int uiElementHeight() const;

private:
	VController *vController{};
	EmuVideoLayer *videoLayer{};
	AltSpeedMode speedMode{AltSpeedMode::fast};
	bool speedToggleActive{};
	// Alt speed was switched on with the toggle key (as opposed to a
	// held key); it stays in effect across menu pauses only, until
	// toggled off, focus is lost, the app is backgrounded, or the
	// content is closed. Kept separate from
	// speedMode so a held key can temporarily override it.
	AltSpeedMode latchedSpeedMode{AltSpeedMode::fast};
	bool speedModeLatched{};

	void applyAltSpeedMode(AltSpeedMode, bool on);
	void updateRunSpeed(AltSpeedMode);
};

}
