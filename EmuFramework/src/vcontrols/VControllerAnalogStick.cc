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

#include <emuframework/VController.hh>
#include <emuframework/InputManager.hh>
import imagine;

namespace EmuEx
{

using namespace IG;

void VControllerAnalogStick::setImage(Gfx::RendererTask &task, Gfx::TextureSpan img)
{
	spriteQuads = {task, {.size = 2}};
	tex = img;
	updateSprite();
}

void VControllerAnalogStick::setSize(int sizeInPixels)
{
	baseArea = makeWindowRectRel({0, 0}, {sizeInPixels, sizeInPixels});
	knobOffset = {};
	updateSprite();
}

void VControllerAnalogStick::setPos(WPt pos, WRect viewBounds)
{
	baseArea.setPos(pos, C2DO);
	baseArea.fitIn(viewBounds);
	updateSprite();
}

std::pair<float, float> VControllerAnalogStick::updateFromPos(WPt pos)
{
	auto center = baseArea.center();
	float radius = baseArea.xSize() / 2.f;
	if(radius <= 0.f)
		return {};
	float dx = (pos.x - center.x) / radius;
	float dy = (pos.y - center.y) / radius;
	float mag = std::hypot(dx, dy);
	// radial deadzone with rescaling so full deflection still reaches 1
	constexpr float deadzone = .12f;
	float outMag = 0.f;
	if(mag > deadzone)
		outMag = std::min((mag - deadzone) / (1.f - deadzone), 1.f);
	float x = mag > 0.f ? dx / mag * outMag : 0.f;
	float y = mag > 0.f ? dy / mag * outMag : 0.f;
	// knob visual follows the clamped touch offset
	float knobMag = std::min(mag, 1.f);
	knobOffset = mag > 0.f
		? WPt{int(dx / mag * knobMag * radius * .55f), int(dy / mag * knobMag * radius * .55f)}
		: WPt{};
	active = true;
	updateSprite();
	return {x, y};
}

void VControllerAnalogStick::resetKnob()
{
	knobOffset = {};
	active = false;
	updateSprite();
}

std::string VControllerAnalogStick::name(const InputManager &mgr) const
{
	return mgr.toString(config.key);
}

void VControllerAnalogStick::transposeKeysForPlayer(const InputManager &mgr, int player)
{
	config.key = mgr.transpose(config.key, player);
}

void VControllerAnalogStick::setAlpha(float a)
{
	alpha = a;
	updateSprite();
}

void VControllerAnalogStick::drawButtons(Gfx::RendererCommands &__restrict__ cmds) const
{
	cmds.drawQuads(spriteQuads, 0, 2);
}

void VControllerAnalogStick::drawBounds(Gfx::RendererCommands &__restrict__) const
{
	// base circle already shows the touch area
}

void VControllerAnalogStick::Config::validate(const InputManager &)
{
	// stick codes are not in the key categories (they are not mappable
	// keys), so only sanity-check that a code is present
	if(!key.codes[0])
		key.codes[0] = 1;
}

void VControllerAnalogStick::updateSprite()
{
	if(!spriteQuads.hasTask() || !baseArea.xSize())
		return;
	auto map = spriteQuads.map(Gfx::BufferMapMode::indirect);
	// base (dimmer) + knob (smaller, brighter while touched)
	Gfx::ILitTexQuad base{{.bounds = baseArea.as<int16_t>(), .color = Gfx::Color{alpha * .7f}, .textureSpan = tex}};
	base.write(map, 0);
	int knobSize = int(baseArea.xSize() * .45f);
	auto knobCenter = baseArea.center() + knobOffset;
	WRect knobArea{{knobCenter.x - knobSize / 2, knobCenter.y - knobSize / 2},
		{knobCenter.x + knobSize / 2, knobCenter.y + knobSize / 2}};
	float knobAlpha = alpha * (active ? 1.f : .85f);
	Gfx::ILitTexQuad knob{{.bounds = knobArea.as<int16_t>(), .color = Gfx::Color{knobAlpha}, .textureSpan = tex}};
	knob.write(map, 1);
}

}
