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

#include <emuframework/EmuOptions.hh>
#include <emuframework/RecentContent.hh>
#include <emuframework/EmuSystem.hh>
#include <emuframework/Option.hh>
import imagine;

namespace EmuEx
{

using namespace IG;

constexpr SystemLogger log{"RecentContent"};

void RecentContent::add(std::string_view fullPath, std::string_view name)
{
	if(fullPath.empty())
		return;
	log.info("adding {} @ {} to recent list, current size:{}", name, fullPath, recentContentList.size());
	RecentContentInfo recent{FS::PathString{fullPath}, FS::FileString{name}};
	eraseFirst(recentContentList, recent); // remove existing entry so it's added to the front
	recentContentList.insert(recentContentList.begin(), recent);
	if(recentContentList.size() > maxRecentContent)
		recentContentList.resize(maxRecentContent);

	/*log.info("list contents:");
	for(auto &e : recentContentList)
	{
		log.info("path: {} name: {}", e.path, e.name);
	}*/
}

void RecentContent::add(const EmuSystem &system)
{
	add(system.contentLocation(), system.contentDisplayName());
}

bool RecentContent::remove(std::string_view path)
{
	auto oldSize = recentContentList.size();
	std::erase_if(recentContentList, [path](const RecentContentInfo &e)
	{
		return e.path == path;
	});
	if(recentContentList.size() == oldSize)
		return false;
	log.info("removed {} from recent list, size:{}", path,
		recentContentList.size());
	return true;
}

void RecentContent::writeConfig(FileIO& io) const
{
	writeOptionValueIfNotDefault(io, CFGKEY_MAX_RECENT_CONTENT, maxRecentContent, defaultMaxRecentContent);
	writeOptionValueIfNotDefault(io, CFGKEY_RECENT_GRID_COLUMNS, gridColumns, gridColumnsAuto);
	writeOptionValueIfNotDefault(io, CFGKEY_RECENT_THUMBNAIL_SIZE, gridThumbnailSize, GridThumbnailSize::Medium);
	writeOptionValueIfNotDefault(io, CFGKEY_RECENT_SHOW_NAMES, gridShowNames, true);
	writeOptionValueIfNotDefault(io, CFGKEY_RECENT_SORT_ORDER, gridSortOrder, GridSortOrder::RecentlyPlayed);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_SORT_ORDER, libraryGridSortOrder, GridSortOrder::NameAZ);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_GRID_COLUMNS, libraryGridColumns, gridColumnsAuto);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_THUMBNAIL_SIZE, libraryGridThumbnailSize, GridThumbnailSize::Medium);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_SHOW_NAMES, libraryGridShowNames, true);
	writeOptionValueIfNotDefault(io, CFGKEY_RECENT_VIEW_MODE, viewMode, ViewMode::List);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_VIEW_MODE, libraryViewMode, ViewMode::Grid);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_SHOW_COLLECTIONS, libraryShowCollections, true);
	writeOptionValueIfNotDefault(io, CFGKEY_RECENT_NAME_SIZE, gridNameSize, NameSize::Normal);
	writeOptionValueIfNotDefault(io, CFGKEY_LIBRARY_NAME_SIZE, libraryGridNameSize, NameSize::Normal);
}

void RecentContent::writeContent(FileIO& io) const
{
	log.info("writing recent content list");
	for(const auto &e : recentContentList)
	{
		auto size = 2 + e.path.size();
		writeOptionValueHeader(io, CFGKEY_RECENT_CONTENT_V2, size);
		io.put(uint16_t(e.path.size()));
		io.write(e.path.data(), e.path.size());
	}
}

bool RecentContent::readConfig(MapIO& io, unsigned key)
{
	switch(key)
	{
		case CFGKEY_MAX_RECENT_CONTENT:
			readOptionValue(io, maxRecentContent);
			return true;
		case CFGKEY_RECENT_GRID_COLUMNS:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				gridColumns = (v >= 2 && v <= 6) ? v : gridColumnsAuto;
			});
			return true;
		case CFGKEY_RECENT_THUMBNAIL_SIZE:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				gridThumbnailSize = v <= 2 ? GridThumbnailSize(v) : GridThumbnailSize::Medium;
			});
			return true;
		case CFGKEY_RECENT_SHOW_NAMES:
			readOptionValue(io, gridShowNames);
			return true;
		case CFGKEY_RECENT_SORT_ORDER:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				gridSortOrder = v <= 3 ? GridSortOrder(v) : GridSortOrder::RecentlyPlayed;
			});
			return true;
		case CFGKEY_LIBRARY_SORT_ORDER:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				libraryGridSortOrder = v <= 3 ? GridSortOrder(v) : GridSortOrder::NameAZ;
			});
			return true;
		case CFGKEY_LIBRARY_GRID_COLUMNS:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				libraryGridColumns = (v >= 2 && v <= 6) ? v : gridColumnsAuto;
			});
			return true;
		case CFGKEY_LIBRARY_THUMBNAIL_SIZE:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				libraryGridThumbnailSize = v <= 2 ? GridThumbnailSize(v) : GridThumbnailSize::Medium;
			});
			return true;
		case CFGKEY_LIBRARY_SHOW_NAMES:
			readOptionValue(io, libraryGridShowNames);
			return true;
		case CFGKEY_RECENT_VIEW_MODE:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				viewMode = v <= 1 ? ViewMode(v) : ViewMode::List;
			});
			return true;
		case CFGKEY_LIBRARY_VIEW_MODE:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				libraryViewMode = v <= 1 ? ViewMode(v) : ViewMode::Grid;
			});
			return true;
		case CFGKEY_LIBRARY_SHOW_COLLECTIONS:
			readOptionValue(io, libraryShowCollections);
			return true;
		case CFGKEY_RECENT_NAME_SIZE:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				gridNameSize = v <= 2 ? NameSize(v) : NameSize::Normal;
			});
			return true;
		case CFGKEY_LIBRARY_NAME_SIZE:
			readOptionValue<uint8_t>(io, [this](uint8_t v)
			{
				libraryGridNameSize = v <= 2 ? NameSize(v) : NameSize::Normal;
			});
			return true;
		default:
			return false;
	}
}

bool RecentContent::readContent(MapIO& io, const EmuSystem& system)
{
	FS::PathString path;
	if(readSizedData<uint16_t>(io, path) == -1)
	{
		log.error("error reading string option");
		return false;
	}
	if(path.empty())
		return true; // don't add empty paths
	auto displayName = system.contentDisplayNameForPath(path);
	if(displayName.empty())
	{
		log.info("skipping missing recent content:{}", path);
		return true;
	}
	RecentContentInfo info{path, displayName};
	const auto &added = recentContentList.emplace_back(info);
	log.info("added game to recent list:{}, name:{}", added.path, added.name);
	return true;
}

}
