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

#include <emuframework/ThumbnailMenuItem.hh>
import imagine;

namespace EmuEx
{

void ThumbnailMenuItem::updateQuad()
{
	int rowH = ySize() * 2; // TableView row height
	if(!thumb || rowH <= 0)
	{
		thumbDisplaySize = {};
		return;
	}
	auto texSize = thumb.size(0);
	if(texSize.x <= 0 || texSize.y <= 0)
	{
		thumbDisplaySize = {};
		return;
	}
	int pad = std::max(2, ySize() / 6);
	int dispH = rowH - pad * 2;
	int dispW = texSize.x * dispH / texSize.y;
	int maxW = rowH * 3 / 2;
	if(dispW > maxW)
	{
		dispW = maxW;
		dispH = texSize.y * dispW / texSize.x;
	}
	thumbDisplaySize = {dispW, dispH};
	quad.write(0, {.bounds = WRect{{0, 0}, thumbDisplaySize}.as<int16_t>()});
}

void ThumbnailMenuItem::place()
{
	MenuItem::place();
	updateQuad();
}

void ThumbnailMenuItem::draw(Gfx::RendererCommands &__restrict__ cmds, MenuItemDrawAttrs attrs) const
{
	if(thumb && thumbDisplaySize.x > 0)
	{
		auto &basicEffect = cmds.basicEffect();
		cmds.setColor(Gfx::ColorName::WHITE);
		auto pos = attrs.rect.pos(LT2DO) +
			WPt{attrs.xIndent, (attrs.rect.ySize() - thumbDisplaySize.y) / 2};
		basicEffect.setModelView(cmds, Gfx::Mat4::makeTranslate(pos));
		cmds.setVertexArray(quad);
		basicEffect.drawSprite(cmds, 0, thumb);
		basicEffect.setModelView(cmds, Gfx::Mat4::ident());
		attrs.xIndent += thumbDisplaySize.x + attrs.xIndent;
	}
	MenuItem::draw(cmds, attrs);
}

}
