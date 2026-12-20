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
import std;
#else
#include <imagine/base/ApplicationContext.hh>
#include <imagine/io/FileIO.hh>
#include <imagine/io/MapIO.hh>
#include <imagine/fs/FSDefs.hh>
#include <vector>
#include <string_view>
#endif

namespace EmuEx
{

class EmuSystem;

using namespace IG;

struct RecentContentInfo
{
	FS::PathString path;
	FS::FileString name;

	constexpr bool operator==(RecentContentInfo const& rhs) const
	{
		return path == rhs.path;
	}
};

class RecentContent
{
public:
	void add(std::string_view path, std::string_view name);
	void add(const EmuSystem &);
	size_t size() const { return recentContentList.size(); }
	auto begin() const { return recentContentList.begin(); }
	auto end() const { return recentContentList.end(); }
	void clear() { recentContentList.clear(); }
	// Remove the entry with this path from the list only;
	// the content file itself is not touched.
	bool remove(std::string_view path);
	void writeConfig(FileIO&) const;
	void writeContent(FileIO&) const;
	bool readConfig(MapIO&, unsigned key);
	bool readContent(MapIO&, const EmuSystem&);

private:
	std::vector<RecentContentInfo> recentContentList;
public:
	static constexpr uint8_t defaultMaxRecentContent{20};
	uint8_t maxRecentContent{defaultMaxRecentContent};

	// Recent grid customization (Pro-only to change; the free package
	// always displays the defaults but keeps stored values untouched
	// so they survive if the config is carried over)
	static constexpr uint8_t gridColumnsAuto{0};
	uint8_t gridColumns{gridColumnsAuto}; // 0 = Auto, otherwise 2-6
	enum class GridThumbnailSize : uint8_t { Small, Medium, Large };
	GridThumbnailSize gridThumbnailSize{GridThumbnailSize::Medium};
	bool gridShowNames{true};
	enum class GridSortOrder : uint8_t { RecentlyPlayed, NameAZ, NameZA, FavoritesFirst };
	GridSortOrder gridSortOrder{GridSortOrder::RecentlyPlayed};
	// Game name text size (free in both packages; readability)
	enum class NameSize : uint8_t { Small, Normal, Large };
	NameSize gridNameSize{NameSize::Normal};
	// Library customize settings are stored separately from Recent
	// and do not inherit the values above; only the sort order
	// default differs (name order instead of history order)
	uint8_t libraryGridColumns{gridColumnsAuto};
	GridThumbnailSize libraryGridThumbnailSize{GridThumbnailSize::Medium};
	bool libraryGridShowNames{true};
	// Collection chip row visibility (free + Pro toggle in the
	// Library customize screen; default shown)
	bool libraryShowCollections{true};
	GridSortOrder libraryGridSortOrder{GridSortOrder::NameAZ};
	NameSize libraryGridNameSize{NameSize::Normal};
	// Grid/List switch is free in both packages (not Pro-gated).
	// Defaults differ so the two screens don't look alike: Recent
	// is a history, so it defaults to List (top = most recent);
	// Library defaults to Grid.
	enum class ViewMode : uint8_t { Grid, List };
	ViewMode viewMode{ViewMode::List};
	ViewMode libraryViewMode{ViewMode::Grid};
};

}
