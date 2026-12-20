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
#include <imagine/gfx/Texture.hh>
#include <imagine/data-type/image/PixmapReader.hh>
#include <imagine/util/enum.hh>
#include <imagine/util/rectangle2.h>
#endif

namespace EmuEx
{

using namespace IG;

enum class AssetFileID: size_t
{
	ui,
	gamepadOverlay,
	keyboardOverlay,
	customize,
	plus,
	search,
	star
};

enum class AssetID: size_t
{
	arrow,
	accept,
	close,
	more,
	fast,
	slow,
	speed,
	menu,
	leftSwitch,
	rightSwitch,
	load,
	save,
	display,
	screenshot,
	openFile,
	rewind,
	gamepadOverlay,
	keyboardOverlay,
	customize,
	plus,
	search,
	star
};

inline constexpr const char *assetFilename[enumCount<AssetFileID>]
{
	"ui.png",
	"gpOverlay.png",
	"kbOverlay.png",
	"customize.png",
	"plus.png",
	"search.png",
	"star.png",
};

struct AssetDesc
{
	AssetFileID fileID;
	FRect texBounds;
	WSize aspectRatio{1, 1};

	constexpr size_t fileIdx() const { return to_underlying(fileID); }
	constexpr auto filename() const { return assetFilename[fileIdx()]; }
};

class AssetManager
{
public:
	AssetManager(ApplicationContext ctx): pixmapReader{ctx} {}
	Gfx::TextureSpan get(Gfx::Renderer&, AssetID) const;
	Gfx::TextureSpan get(Gfx::Renderer&, AssetDesc) const;
	Gfx::TextureSpan collectTextCloseAsset(Gfx::Renderer&) const;

private:
	mutable Gfx::Texture assetBuffImg[enumCount<AssetFileID>];
public:
	[[no_unique_address]] Data::PixmapReader pixmapReader;
};

}
