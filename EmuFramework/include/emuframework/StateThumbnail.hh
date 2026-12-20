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
#include <map>
#include <string>
#include <vector>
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

// Content (game list) thumbnails use the same format, but live in the
// app folder (EmuEx/<system>/thumbnails/<content name>.thumb), never
// next to the ROM, so browsing a ROM folder leaves no generated files
// behind. This is independent of the Saves location setting: even
// Same As Content / custom saves keep list thumbnails in the app
// folder. contentName is the game name without its file extension;
// same-named games share one thumbnail (the Library already collapses
// same-named entries to one). The dedicated thumbnails folder keeps
// these apart from save/state files and their ".thumb" sidecars.
FS::PathString contentThumbnailPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	bool createDirectory = false);

// The folder contentThumbnailPath() files live in
// (EmuEx/<system>/thumbnails), for Backup/Restore, which enumerates
// it once per all-games run instead of resolving each game's file.
FS::PathString contentThumbnailDirectory(ApplicationContext ctx,
	std::string_view shortSystemName, bool createDirectory = false);

// Pre-app-folder location: "<rom file>.thumb" next to the ROM. Only
// read as a fallback/adoption source; never written anymore.
FS::PathString legacyContentThumbnailPath(CStringView contentPath);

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

// Load a game-list thumbnail from the app folder. If it is missing or
// invalid there, fall back to the legacy ROM-adjacent file (derived
// from legacyContentPath) and, when that decodes, copy it into the
// app folder for next time. The ROM-adjacent copy is kept as a
// leftover, never deleted.
Gfx::Texture loadContentThumbnail(Gfx::Renderer &r, ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	CStringView legacyContentPath);

// Per-game Library metadata: favorite flag (free), custom display
// name, cover display mode and collection memberships (Pro),
// keyed by content name like the thumbnails above. Stored as
// "<content name>.meta" (plain key=value lines; memberships are
// repeated "col=<name>" lines) in the same thumbnails folder,
// next to the optional custom cover image "<content name>.cover"
// (same BTH1 format as thumbnails, so it never collides with the
// screenshot thumbnail and survives being overwritten by
// gameplay). Keeping both in the thumbnails folder lets
// Backup/Restore/Auto Backup carry them with the existing
// per-game thumbnail routing. Metadata is kept even when the
// game leaves the Library/Recent list, so re-adding it restores
// the favorite/name/cover/collections.
struct ContentMeta
{
	bool favorite{};
	std::string displayName; // empty = use the content name
	bool coverFill{}; // true = crop to fill 4:3, false = fit whole
	bool hasCover{};
	std::vector<std::string> collections; // collection names
	bool empty() const
	{
		return !favorite && displayName.empty() && !hasCover &&
			collections.empty();
	}
};

// Collection definitions (names, in creation order) live in
// "collections.meta" in the same thumbnails folder, one
// "col=<name>" line each. The name is deliberate: Backup's
// thumbnails-folder discovery reads it as the metadata of a
// pseudo-game "collections", so all-games Backup/Restore carries
// the definitions (including empty collections) with no special
// routing, and a game actually named "collections" would share
// the file. Memberships also name their collections, so a
// single-game Auto Backup restored on its own still recreates
// the collections it references even without the definitions.
std::vector<std::string> loadCollectionDefinitions(
	ApplicationContext ctx, std::string_view shortSystemName);

// The Library list itself is deliberately NOT backed up: its
// paths are content URIs whose permission does not transfer to
// another package/install, so a restored list only showed
// entries that would not open. After a Restore the Library is
// empty until the user re-scans; the name-keyed metadata above
// (.meta/.cover/collections.meta) is backed up and reattaches
// by name on that re-scan. Older versions mirrored the list
// into "library.meta" in the thumbnails folder and Backup
// carried it as a pseudo-game; remove that legacy mirror so it
// can never resurrect a stale list. Backup/Restore also skip
// the file by name (see BackupFolder.cc).
void removeLibraryListMirror(ApplicationContext ctx,
	std::string_view shortSystemName);
bool saveCollectionDefinitions(ApplicationContext ctx,
	std::string_view shortSystemName,
	const std::vector<std::string> &names);

FS::PathString contentMetaPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	bool createDirectory = false);
FS::PathString contentCoverPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	bool createDirectory = false);

// Read every "<name>.meta" / "<name>.cover" in the thumbnails
// folder in one enumeration, keyed by content name. Only games
// the user customized have files, so this stays cheap for a
// 1000-entry library.
std::map<std::string, ContentMeta> loadAllContentMeta(
	ApplicationContext ctx, std::string_view shortSystemName);

// Write (or, when meta is empty and has no cover, remove) the
// .meta file for one game.
bool saveContentMeta(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	const ContentMeta &meta);

// Store pix as the game's custom cover (downscaled like a
// thumbnail, aspect preserved) and load it back as a texture.
bool writeContentCover(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	PixmapView pix);
Gfx::Texture loadContentCover(Gfx::Renderer &r, ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName);
bool removeContentCover(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName);

}
