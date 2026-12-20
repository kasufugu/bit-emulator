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

#include <emuframework/EmuInputView.hh>
#include <emuframework/EmuApp.hh>
#include "../InputDeviceData.hh"
import imagine;

namespace EmuEx
{

[[maybe_unused]] constexpr SystemLogger log{"EmuInputView"};

EmuInputView::EmuInputView() {}

EmuInputView::EmuInputView(ViewAttachParams attach, VController &vCtrl, EmuVideoLayer &videoLayer):
	View(attach),
	vController{&vCtrl},
	videoLayer{&videoLayer} {}

void EmuInputView::draw(Gfx::RendererCommands&__restrict__ cmds, ViewDrawParams) const
{
	vController->draw(cmds);
}

void EmuInputView::place()
{
	vController->place();
}

void EmuInputView::resetInput(bool keepLatchedAltSpeed)
{
	vController->resetInput();
	if(keepLatchedAltSpeed && speedModeLatched)
	{
		// Re-apply the toggled mode: pausing for the menu reset the
		// run speed to normal, but the toggle itself stays on so
		// emulation resumes at the alt speed.
		speedToggleActive = true;
		speedMode = latchedSpeedMode;
		vController->updateAltSpeedModeInput(latchedSpeedMode, true);
		updateRunSpeed(latchedSpeedMode);
	}
	else
	{
		// Focus regain / app resume: drop the toggle as well so
		// emulation resumes at normal speed.
		speedModeLatched = false;
		speedToggleActive = false;
		vController->updateAltSpeedModeInput({}, false);
		app().setRunSpeed(1.);
	}
}

void EmuInputView::clearAltSpeedMode()
{
	speedModeLatched = false;
	speedToggleActive = false;
	if(vController)
		vController->updateAltSpeedModeInput({}, false);
	// The run speed itself must also return to normal: clearing only
	// the latch/icon left frameRateMultiplier at the alt speed, so the
	// next content (or the same one after background/focus loss) ran
	// fast-forwarded with a grey FF button.
	app().setRunSpeed(1.);
}

bool EmuInputView::toggleAltSpeedMode(AltSpeedMode mode)
{
	if(speedModeLatched && latchedSpeedMode == mode)
	{
		speedModeLatched = false;
		applyAltSpeedMode(mode, false);
	}
	else
	{
		speedModeLatched = true;
		latchedSpeedMode = mode;
		applyAltSpeedMode(mode, true);
	}
	return speedToggleActive;
}

bool EmuInputView::setAltSpeedMode(AltSpeedMode mode, bool on)
{
	// Held alt speed key: momentary, does not change the toggled state.
	// Releasing it falls back to the toggled mode if one is latched.
	if(on)
		applyAltSpeedMode(mode, true);
	else if(speedModeLatched)
		applyAltSpeedMode(latchedSpeedMode, true);
	else
		applyAltSpeedMode(mode, false);
	return speedToggleActive;
}

void EmuInputView::applyAltSpeedMode(AltSpeedMode mode, bool on)
{
	if(speedToggleActive == on && (!on || speedMode == mode))
		return;
	speedToggleActive = on;
	if(on)
		speedMode = mode;
	vController->updateAltSpeedModeInput(mode, on);
	updateRunSpeed(mode);
}

void EmuInputView::updateRunSpeed(AltSpeedMode mode)
{
	app().setRunSpeed(speedToggleActive ? app().altSpeedAsDouble(mode) : 1.);
}

bool EmuInputView::inputEvent(const Input::Event& e, ViewInputEventParams)
{
	return e.visit(overloaded
	{
		[&](const Input::MotionEvent &motionEv)
		{
			if(motionEv.isJoystick())
			{
				auto *dev = motionEv.device();
				if(!dev)
					return false;
				int player = inputDevData(*dev).devConf.sessionConfig(app().inputManager).player;
				if(player < 0)
					player = 0; // multi-player device: analog goes to player 1
				return app().system().handleAnalogAxisInput(player,
					Input::AxisId(motionEv.metaKeyBits()), motionEv.posF().x);
			}
			if(!motionEv.isPointer())
				return false;
			return vController->pointerInputEvent(motionEv, videoLayer->contentRect());
		},
		[&](const Input::KeyEvent &keyEv)
		{
			if(vController->keyInput(keyEv))
				return true;
			auto &emuApp = app();
			auto &devData = inputDevData(*keyEv.device());
			const auto &actionTable = devData.actionTable;
			if(!actionTable.size()) [[unlikely]]
				return false;
			assume(keyEv.device());
			const auto &actionGroup = actionTable[keyEv.key()];
			bool isPushed = keyEv.pushed();
			bool isRepeated = keyEv.repeated();
			bool didAction = false;
			static constexpr bool printKeyEvent = false;
			if(printKeyEvent && !isRepeated)
			{
				app().postMessage(std::format("{} key: {} from device: {}",
					isPushed ? "pushed" : "released", keyEv.device()->keyName(keyEv.key()),
					keyEv.device()->name()));
			}
			devData.updateInputKey(keyEv);
			for(auto keyInfo : actionGroup)
			{
				if(!keyInfo)
					break;
				didAction = true;
				if(isRepeated) // only consume the event
					break;
				if(keyInfo.isComboKey())
				{
					auto &comboKeyMapping = devData.keyCombos[keyInfo.codes[1]];
					if(isPushed)
					{
						if(devData.keysArePushed(comboKeyMapping.mapKey))
						{
							emuApp.handleKeyInput(comboKeyMapping.key, e);
							break; // combo keys are always first and short-circuit the loop when pushed (e.g. "Shift + A" doesn't trigger "A")
						}
					}
					else
					{
						emuApp.handleKeyInput(comboKeyMapping.key, e);
					}
				}
				else
				{
					if(emuApp.handleKeyInput(keyInfo, e))
						break;
				}
			}
			return didAction
				|| keyEv.isGamepad() // consume all gamepad events
				|| devData.devConf.shouldHandleUnboundKeys;
		}
	});
}

void EmuInputView::setSystemGestureExclusion(bool on)
{
	if(on)
	{
		auto rectsSize = vController->deviceElements().size();
		WRect rects[rectsSize];
		for(auto &&[i, e] : enumerate(vController->deviceElements()))
		{
			rects[i] = e.realBounds();
		}
		window().setSystemGestureExclusionRects({rects, rectsSize});
	}
	else
		window().setSystemGestureExclusionRects({});
}

int EmuInputView::uiElementHeight() const
{
	if(!vController)
		return 0;
	return View::navBarHeight(vController->face());
}

}
