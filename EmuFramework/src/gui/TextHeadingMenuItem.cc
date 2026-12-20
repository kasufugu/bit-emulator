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

#include <emuframework/TextHeadingMenuItem.hh>
import imagine;

namespace EmuEx
{

void TextHeadingMenuItem::draw(Gfx::RendererCommands &__restrict__ cmds, MenuItemDrawAttrs attrs) const
{
	if(bgQuad)
	{
		// faint gray shared by the whole framework (not a per-system
		// accent color); white heading text stays fully readable on it
		static constexpr Gfx::Color headingBgColor{.08f, .08f, .08f, 1.f};
		auto &basicEffect = cmds.basicEffect();
		cmds.set(Gfx::BlendMode::ALPHA);
		cmds.setColor(headingBgColor);
		basicEffect.disableTexture(cmds);
		basicEffect.setModelView(cmds, Gfx::Mat4::makeTranslateScale(attrs.rect));
		cmds.drawQuad(bgQuad, 0);
		basicEffect.setModelView(cmds, Gfx::Mat4::ident());
	}
	MenuItem::draw(cmds, attrs);
}

}
