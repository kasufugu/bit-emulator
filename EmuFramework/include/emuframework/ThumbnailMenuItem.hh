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

#ifdef IG_USE_MODULES
import imagine;
#else
#include <imagine/gfx/Quads.hh>
#include <imagine/gfx/Texture.hh>
#include <imagine/gui/MenuItem.hh>
#endif

namespace EmuEx
{

using namespace IG;

// A table row: the usual text, plus a small thumbnail image on the left
// when one exists. The row height is unchanged. The thumbnail texture is
// kept while the owning view exists (released when the view is destroyed),
// so it costs nothing while playing. It must not be released on hide:
// backgrounding the app hides the view, but returning to the foreground
// does not show it again.
class ThumbnailMenuItem : public TextMenuItem
{
public:
	ThumbnailMenuItem() = default;

	ThumbnailMenuItem(UTF16Convertible auto &&name, ViewAttachParams attach, SelectDelegate onSelect):
		TextMenuItem{IG_forward(name), attach, onSelect},
		quad{attach.rendererTask, {.size = 1}} {}

	void setThumbnail(Gfx::Texture &&tex)
	{
		thumb = std::move(tex);
		updateQuad();
	}

	void clearThumbnail()
	{
		thumb = {};
		thumbDisplaySize = {};
	}

	bool hasThumbnail() const { return (bool)thumb; }

	void place() override;
	void draw(Gfx::RendererCommands &__restrict__ cmds, MenuItemDrawAttrs attrs) const override;

private:
	Gfx::Texture thumb;
	Gfx::ITexQuads quad;
	WSize thumbDisplaySize{};

	void updateQuad();
};

}
