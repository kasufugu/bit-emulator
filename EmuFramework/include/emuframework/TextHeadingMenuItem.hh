#pragma once

/*  This file is part of EmuFramework.

	EmuFramework is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	EmuFramework is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with EmuFramework.  If not, see <http://www.gnu.org/licenses/> */

#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gfx/Quads.hh>
#include <imagine/gui/MenuItem.hh>
#endif

namespace EmuEx
{

using namespace IG;

// Heading row with a faint gray background band across the whole row,
// so section breaks read at a glance on the black menu background.
// The class intentionally has the same name as IG::TextHeadingMenuItem:
// every heading in the framework and in the per-system menu views is
// declared unqualified inside namespace EmuEx, so this type shadows the
// Imagine one there and all headings get the band without changing
// Imagine or each system. The Imagine class is still available as
// IG::TextHeadingMenuItem if a plain heading is ever needed.
class TextHeadingMenuItem : public IG::TextHeadingMenuItem
{
public:
	TextHeadingMenuItem() = default;

	TextHeadingMenuItem(UTF16Convertible auto &&name, ViewAttachParams attach,
		IG::MenuItem::Config conf = IG::MenuItem::Config{}):
		IG::TextHeadingMenuItem{IG_forward(name), attach, conf},
		bgQuad{attach.rendererTask, {.size = 1}}
	{
		bgQuad.write(0, {.bounds = {{}, {1, 1}}});
	}

	TextHeadingMenuItem(TextHeadingMenuItem &&) = default;
	TextHeadingMenuItem &operator=(TextHeadingMenuItem &&) = default;

	void draw(Gfx::RendererCommands &__restrict__ cmds, MenuItemDrawAttrs attrs) const override;

private:
	Gfx::IQuads bgQuad;
};

}
