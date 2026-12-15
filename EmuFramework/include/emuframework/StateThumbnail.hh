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

#include <emuframework/defs.hh>
#ifndef IG_USE_MODULES
#include <imagine/base/ApplicationContext.hh>
#include <imagine/fs/FS.hh>
#include <imagine/gfx/Texture.hh>
#include <imagine/pixmap/Pixmap.hh>
#include <imagine/util/string/CStringView.hh>
#endif

namespace EmuEx
{

using namespace IG;

// Save-state thumbnails are stored next to the state file as a small
// sidecar ("<state file>.thumb"): a tiny header followed by gzip-compressed
// RGB565 pixels, at most 256px wide. The format is deliberately trivial so
// writing/reading needs no image codec and works through the same file URI
// layer as the state files themselves (including SAF locations).

FS::PathString stateThumbnailPath(CStringView statePath);

// Content (game list) thumbnails use the same format, stored next to the
// ROM file as "<rom file>.thumb" so list views can derive the path from
// the content path alone and the image travels with the game. This can't
// collide with state thumbnails, which append ".thumb" to the state file
// name (which already carries its slot extension).
FS::PathString contentThumbnailPath(CStringView contentPath);

// Scale/convert/compress pix and write it to path. Only called once per
// state save, never in the per-frame path. Returns false on any failure;
// callers must not let that affect the state save itself.
// displayAspectRatio is the aspect the frame is shown at on screen; frame
// pixels are not necessarily square (e.g. Saturn hi-res modes are 704px
// wide but displayed at 4:3), so the thumbnail is resampled to that
// aspect instead of keeping the raw pixel dimensions. 0 keeps raw aspect.
bool writeStateThumbnail(ApplicationContext ctx, PixmapView pix, CStringView path,
	float displayAspectRatio = 0.f);

// Read and decode a thumbnail into a texture. Returns an empty texture if
// the file is missing or invalid (e.g. states saved before thumbnails
// existed), in which case callers fall back to text-only display.
Gfx::Texture loadStateThumbnail(Gfx::Renderer &r, ApplicationContext ctx, CStringView path);

}
