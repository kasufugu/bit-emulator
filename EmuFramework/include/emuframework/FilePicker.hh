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

#include <emuframework/EmuSystem.hh>
#include <emuframework/EmuAppHelper.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/base/CustomEvent.hh>
#include <imagine/gfx/Quads.hh>
#include <imagine/gfx/Texture.hh>
#include <imagine/gui/FSPicker.hh>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#endif

namespace EmuEx
{

using namespace IG;

class FilePicker : public FSPicker, public EmuAppHelper
{
public:
	FilePicker(ViewAttachParams, FSPicker::Mode, NameFilterFunc, const Input::Event &, bool includeArchives = true);
	FilePicker(ViewAttachParams, EmuApp &, FSPicker::Mode, NameFilterFunc, const Input::Event &, bool includeArchives = true);
	static std::unique_ptr<FilePicker> forBenchmarking(ViewAttachParams, const Input::Event &, bool singleDir = false);
	static std::unique_ptr<FilePicker> forLoading(ViewAttachParams, const Input::Event &, bool singleDir = false,
		EmuSystemCreateParams params = {});
	static std::unique_ptr<FilePicker> forMediaChange(ViewAttachParams, const Input::Event &,
		NameFilterFunc filter, FSPicker::OnSelectPathDelegate, bool singleDir = false);
	static std::unique_ptr<FilePicker> forMediaCreation(ViewAttachParams, const Input::Event &);
	static std::unique_ptr<FilePicker> forMediaCreation(ViewAttachParams);
	// Directory selection for path options (Saves, Screenshots,
	// Sync Folder). Opens only the system folder picker: no view is
	// pushed underneath it, so neither a selection nor a cancel
	// lands on the in-app browser or the File Locations chooser;
	// the opening screen stays in place and onSelect runs there.
	// Only when no system picker exists does this fall back to the
	// in-app FSPicker (at the configured folder when set, otherwise
	// the File Locations chooser instead of the ROM folder listing,
	// whose title-tap route to other locations is undiscoverable).
	static void selectDirectory(ViewAttachParams, const Input::Event &,
		std::string_view currentCustomPath,
		std::function<void(CStringView path, std::string_view displayName)> onSelect);
	// Single-file counterpart for BIOS/system-file options: opens
	// only the system document picker, falling back to the in-app
	// browser when no system picker exists. The filter is checked
	// against the picked display name (the system picker cannot
	// filter by extension); onSelect returns false to reject the
	// file and stay on the opening screen.
	static void selectSingleFile(ViewAttachParams, const Input::Event &,
		NameFilterFunc filter, bool includeArchives,
		std::string_view initialDir,
		std::function<bool(CStringView path, std::string_view displayName)> onSelect);
	void onShow() override;
	void prepareDraw() override;
	void draw(Gfx::RendererCommands &__restrict__, ViewDrawParams = {}) const override;

private:
	// Game-list thumbnails are only decoded for rows currently on screen,
	// a few per frame, and kept in a small capped cache (negative results
	// included) so folders with hundreds of ROMs stay light. Textures live
	// as long as the picker does and are never released on hide, matching
	// the state-slot thumbnails.
	struct ThumbCacheEntry
	{
		Gfx::Texture tex{};
	};
	static constexpr size_t maxCachedThumbs = 48;
	static constexpr int maxThumbLoadsPerFrame = 4;

	// fallback-browser selection callback (see selectDirectory)
	std::function<void(CStringView, std::string_view)> directorySelectCallback;
	std::function<bool(CStringView, std::string_view)> fileSelectCallback;
	bool showLocationsOnEmptyPath{};
	bool showLocationsOnShow{};
	bool didShowLocations{};
	bool showThumbnails{};
	const View *fileTablePtr{};
	std::unordered_map<std::string, ThumbCacheEntry> thumbCache{};
	std::deque<std::string> thumbCacheOrder{};
	Gfx::ITexQuads thumbQuad{};
	// prepareDraw() only runs on show/resume, not per frame, and the
	// directory listing finishes asynchronously after that, so draw()
	// asks for thumbnail loads through this event (main thread) whenever
	// visible rows aren't cached yet.
	CustomEvent thumbLoadEvent;

	bool showingFileTable() const;
	std::pair<int, int> visibleRowRange() const;
	void loadVisibleThumbnails();
};

}
