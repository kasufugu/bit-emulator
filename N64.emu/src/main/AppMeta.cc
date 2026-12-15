/*  This file is part of BitN64.

	BitN64 is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	BitN64 is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with BitN64.  If not, see <http://www.gnu.org/licenses/> */

#include <emuframework/macros.h>
import system;
import emuex;
import imagine;
import std;
#include <emuframework/EmuAppInlines.hh>

namespace EmuEx
{

const std::string_view AppMeta::creditsViewStr{CREDITS_INFO_STRING "(c) 2026\nBitEmulator\n(KasuFugu Family)\n\nEmulator core:\nMupen64Plus-Next\n(GLideN64 / Angrylion)\n(GPLv2)\n\nFrontend based on\nEmuFramework by\nRobert Broglia\nwww.explusalpha.com"};
const std::string_view AppMeta::configFilename{"N64Emu.config"};
// Mupen64Plus-Next outputs a fixed 44100Hz (same situation as
// BitPS); without forcing, the framework would drain the buffer
// at the device native rate and underrun periodically.
const int AppMeta::forcedSoundRate{44100};
const bool AppMeta::hasRectangularPixels{true};
const bool AppMeta::hasPALVideoSystem{true};
const bool AppMeta::stateSizeChangesAtRuntime{true};
const int AppMeta::maxPlayers{2};
const bool AppMeta::needsGlobalInstance{true};
const NameFilterFunc AppMeta::defaultFsFilter{hasN64Extension};

constexpr auto dpadKeyInfo = makeArray<KeyInfo>
(
	N64Key::Up,
	N64Key::Right,
	N64Key::Down,
	N64Key::Left
);

constexpr auto startKeyInfo = makeArray<KeyInfo>(N64Key::Start);

// staggered diamond order: bottom, right, left, top
constexpr auto cButtonKeyInfo = makeArray<KeyInfo>
(
	N64Key::CDown,
	N64Key::CRight,
	N64Key::CLeft,
	N64Key::CUp
);

constexpr auto shoulderKeyInfo = makeArray<KeyInfo>
(
	N64Key::L,
	N64Key::R,
	N64Key::Z
);

constexpr auto stickKeyInfo = makeArray<KeyInfo>(N64Key::Stick);
constexpr auto turboFaceKeyInfo = turbo(makeArray<KeyInfo>(N64Key::A, N64Key::B));
constexpr auto turboCKeyInfo = turbo(cButtonKeyInfo);
constexpr auto turboShoulderKeyInfo = turbo(shoulderKeyInfo);
// bn-diag: L alone on the outer (left) edge like the real
// pad's left shoulder; Z sits left of R on the right side.
// Z is often held together with stick movement (crouch /
// long jump, Z-targeting), so keeping it off the stick
// thumb's side avoids the left thumb having to leave the
// stick to reach it.
constexpr auto lKeyInfo = makeArray<KeyInfo>(N64Key::L);
constexpr auto rKeyInfo = makeArray<KeyInfo>(N64Key::Z, N64Key::R);

constexpr auto gpKeyInfo = concatToArrayNow<dpadKeyInfo, startKeyInfo,
	makeArray<KeyInfo>(N64Key::A, N64Key::B), cButtonKeyInfo, shoulderKeyInfo,
	turboFaceKeyInfo, turboCKeyInfo, turboShoulderKeyInfo>;
constexpr auto gp2KeyInfo = transpose(gpKeyInfo, 1);

std::span<const KeyCategory> AppMeta::keyCategories()
{
	static constexpr std::array categories
	{
		KeyCategory{"Gamepad", gpKeyInfo},
		KeyCategory{"Gamepad 2", gp2KeyInfo, 1},
	};
	return categories;
}

std::string_view AppMeta::systemKeyCodeToString(KeyCode c)
{
	switch(N64Key(c))
	{
		case N64Key::Up: return "Up";
		case N64Key::Right: return "Right";
		case N64Key::Down: return "Down";
		case N64Key::Left: return "Left";
		case N64Key::Start: return "Start";
		case N64Key::A: return "A";
		case N64Key::B: return "B";
		case N64Key::L: return "L";
		case N64Key::R: return "R";
		case N64Key::Z: return "Z";
		case N64Key::CUp: return "C-Up";
		case N64Key::CRight: return "C-Right";
		case N64Key::CDown: return "C-Down";
		case N64Key::CLeft: return "C-Left";
		case N64Key::Stick: return "Stick";
		default: return "";
	}
}

std::span<const KeyConfigDesc> AppMeta::defaultKeyConfigs()
{
	using namespace Input;

	static constexpr std::array pcKeyboardMap
	{
		KeyMapping{N64Key::Up, Keycode::UP},
		KeyMapping{N64Key::Right, Keycode::RIGHT},
		KeyMapping{N64Key::Down, Keycode::DOWN},
		KeyMapping{N64Key::Left, Keycode::LEFT},
		KeyMapping{N64Key::Start, Keycode::ENTER},
		KeyMapping{N64Key::A, Keycode::X},
		KeyMapping{N64Key::B, Keycode::Z},
		KeyMapping{N64Key::L, Keycode::Q},
		KeyMapping{N64Key::R, Keycode::E},
		KeyMapping{N64Key::Z, Keycode::SPACE},
		KeyMapping{N64Key::CUp, Keycode::I},
		KeyMapping{N64Key::CRight, Keycode::L},
		KeyMapping{N64Key::CDown, Keycode::K},
		KeyMapping{N64Key::CLeft, Keycode::J},
	};

	static constexpr std::array genericGamepadMap
	{
		KeyMapping{N64Key::Up, Keycode::UP},
		KeyMapping{N64Key::Right, Keycode::RIGHT},
		KeyMapping{N64Key::Down, Keycode::DOWN},
		KeyMapping{N64Key::Left, Keycode::LEFT},
		KeyMapping{N64Key::Start, Keycode::GAME_START},
		KeyMapping{N64Key::A, Keycode::GAME_A},
		KeyMapping{N64Key::B, Keycode::GAME_X},
		KeyMapping{N64Key::L, Keycode::GAME_L1},
		KeyMapping{N64Key::R, Keycode::GAME_R1},
		KeyMapping{N64Key::Z, Keycode::GAME_L2},
		KeyMapping{N64Key::Z, Keycode::GAME_R2},
		KeyMapping{N64Key::CUp, Keycode::GAME_Y},
		KeyMapping{N64Key::CRight, Keycode::GAME_B},
		// C-Down / C-Left have no free face buttons left; they are
		// on the touch overlay and remappable in Key Config
	};

	static constexpr std::array wiimoteMap
	{
		KeyMapping{N64Key::Up, WiimoteKey::UP},
		KeyMapping{N64Key::Right, WiimoteKey::RIGHT},
		KeyMapping{N64Key::Down, WiimoteKey::DOWN},
		KeyMapping{N64Key::Left, WiimoteKey::LEFT},
		KeyMapping{N64Key::A, WiimoteKey::_1},
		KeyMapping{N64Key::B, WiimoteKey::_2},
		KeyMapping{N64Key::Start, WiimoteKey::PLUS},
	};

	// fast-forward on both stick clicks (toggle), same as BitPS:
	// L2/R2 are game buttons (Z) here
	static constexpr std::array n64GamepadAppKeyCodeMap
	{
		KeyMapping{KeyInfo::appKey(AppKeyCode::openSystemActions), Keycode::GAME_MODE},
		KeyMapping{KeyInfo::appKey(AppKeyCode::toggleFastForward), {Keycode::GAME_LEFT_THUMB, Keycode::GAME_RIGHT_THUMB}},
		KeyMapping{KeyInfo::appKey(AppKeyCode::openMenu), Keycode::BACK},
	};

	return genericKeyConfigs<pcKeyboardMap, genericGamepadMap, wiimoteMap, n64GamepadAppKeyCodeMap>();
}

bool AppMeta::allowsTurboModifier(KeyCode c)
{
	switch(N64Key(c))
	{
		case N64Key::A ... N64Key::CLeft:
			return true;
		default: return false;
	}
}

constexpr FRect gpImageCoords(IRect cellRelBounds)
{
	constexpr F2Size imageSize{256, 256};
	constexpr int cellSize = 32;
	return (cellRelBounds.relToAbs() * cellSize).as<float>() / imageSize;
}

AssetDesc AppMeta::vControllerAssetDesc(KeyInfo key)
{
	constexpr struct VirtualControllerAssets
	{
		AssetDesc dpad{AssetFileID::gamepadOverlay, gpImageCoords({{}, {4, 4}})},

		a{AssetFileID::gamepadOverlay,      gpImageCoords({{4, 0}, {2, 2}})},
		b{AssetFileID::gamepadOverlay,      gpImageCoords({{6, 0}, {2, 2}})},
		cUp{AssetFileID::gamepadOverlay,    gpImageCoords({{4, 2}, {2, 2}})},
		cRight{AssetFileID::gamepadOverlay, gpImageCoords({{6, 2}, {2, 2}})},
		cDown{AssetFileID::gamepadOverlay,  gpImageCoords({{0, 4}, {2, 2}})},
		cLeft{AssetFileID::gamepadOverlay,  gpImageCoords({{2, 4}, {2, 2}})},
		l{AssetFileID::gamepadOverlay,      gpImageCoords({{4, 4}, {2, 2}})},
		r{AssetFileID::gamepadOverlay,      gpImageCoords({{6, 4}, {2, 2}})},
		z{AssetFileID::gamepadOverlay,      gpImageCoords({{0, 6}, {2, 2}})},
		stick{AssetFileID::gamepadOverlay,  gpImageCoords({{2, 6}, {2, 2}})},
		start{AssetFileID::gamepadOverlay,  gpImageCoords({{6, 6}, {2, 1}}), {1, 2}},

		blank{AssetFileID::gamepadOverlay, gpImageCoords({{4, 6}, {2, 2}})};
	} virtualControllerAssets;

	if(key[0] == 0)
		return virtualControllerAssets.dpad;
	switch(N64Key(key[0]))
	{
		case N64Key::A: return virtualControllerAssets.a;
		case N64Key::B: return virtualControllerAssets.b;
		case N64Key::CUp: return virtualControllerAssets.cUp;
		case N64Key::CRight: return virtualControllerAssets.cRight;
		case N64Key::CDown: return virtualControllerAssets.cDown;
		case N64Key::CLeft: return virtualControllerAssets.cLeft;
		case N64Key::L: return virtualControllerAssets.l;
		case N64Key::R: return virtualControllerAssets.r;
		case N64Key::Z: return virtualControllerAssets.z;
		case N64Key::Stick: return virtualControllerAssets.stick;
		case N64Key::Start: return virtualControllerAssets.start;
		default: return virtualControllerAssets.blank;
	}
}

SystemInputDeviceDesc AppMeta::inputDeviceDesc(int idx)
{
	// an-diag: component order drives the framework's default
	// stacking (bottom-first per side; when the side alternates,
	// the new element's centre lines up with the previous one).
	// The old order (Stick, D-Pad, A/B, C, Z/L, R) stacked each
	// side independently and aligned A/B to the D-pad centre,
	// pushing the right side ~100mm tall so fitIn clamping
	// overlapped A with C-Down on device. Alternating sides
	// pairs the rows instead: Stick/A-B at the bottom corners
	// (the two main inputs), C diamond/D-Pad in the middle,
	// L and Z/R shoulders on top (Z left of R, bn-diag: Z is
	// held together with stick movement, so it belongs on
	// the opposite side from the stick thumb), Start centred
	// at the bottom --
	// close to the real pad (centre stick is not usable for
	// thumbs, so the stick takes the bottom-left corner and
	// the D-pad sits above it). The same stack is used for
	// portrait (extra bottom padding), where it occupies the
	// lower half under the video.
	// B/A order puts A, the main button, at the outer corner.
	static constexpr std::array abKeyInfo = makeArray<KeyInfo>(N64Key::B, N64Key::A);
	static constexpr std::array gamepadComponents
	{
		InputComponentDesc{"Stick", stickKeyInfo, InputComponent::analogStick, LB2DO},
		InputComponentDesc{"A/B Buttons", abKeyInfo, InputComponent::button, RB2DO},
		InputComponentDesc{"C Buttons", cButtonKeyInfo, InputComponent::button, RB2DO, {.staggeredLayout = true}},
		InputComponentDesc{"D-Pad", dpadKeyInfo, InputComponent::dPad, LB2DO},
		InputComponentDesc{"L", lKeyInfo, InputComponent::trigger, LB2DO},
		InputComponentDesc{"Z/R", rKeyInfo, InputComponent::trigger, RB2DO, {.rowSize = 2}},
		InputComponentDesc{"Start", startKeyInfo, InputComponent::button, CB2DO},
	};
	static constexpr SystemInputDeviceDesc gamepadDesc{"Gamepad", gamepadComponents};
	return gamepadDesc;
}

void AppMeta::onCustomizeNavView(AppNavView& view)
{
	const Gfx::LGradientStopDesc navViewGrad[] =
	{
		{ .0, Gfx::PackedColor::format.build(84./255., 87./255., 95./255., 1.) },
		{ .3, Gfx::PackedColor::format.build(84./255., 87./255., 95./255., 1.) },
		{ .97, Gfx::PackedColor::format.build((84./255.) * .65, (87./255.) * .65, (95./255.) * .65, 1.) },
		{ 1., view.separatorColor() },
	};
	view.setBackgroundGradient(navViewGrad);
}

}
