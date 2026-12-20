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
#include <imagine/io/FileIO.hh>
#include <imagine/io/MapIO.hh>
#include <imagine/fs/FSDefs.hh>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>
#endif

namespace EmuEx
{

using namespace IG;

// One game in the Library: the path to launch and the display name
// captured at scan time. The scanned folder itself is not kept, and
// the display name is stored so restoring a 1000-entry library never
// queries the SAF provider per entry.
struct LibraryContentInfo
{
	FS::PathString path;
	FS::FileString name;
};

// The single Library list, built by scanning a folder (recursively)
// or adding individual files. Entries are kept sorted by name;
// duplicates (same normalized name) collapse to the first one found.
class LibraryContent
{
public:
	struct MergeResult
	{
		size_t added{};
		size_t duplicates{};
		// duplicates whose existing entry was re-pointed at the
		// newly found path (subset of duplicates)
		size_t repointed{};
		// first newly added entry, for scrolling it into view
		LibraryContentInfo firstAdded{};
	};

	size_t size() const { return entries.size(); }
	bool empty() const { return entries.empty(); }
	auto begin() const { return entries.begin(); }
	auto end() const { return entries.end(); }
	void clear() { entries.clear(); }
	// Remove the entry with this path from the list only;
	// the content file itself is not touched.
	bool remove(std::string_view path);

	// Merge scanned/added entries into the library. Duplicates
	// (same normalized name, or exact path) are not added again,
	// but a same-name entry that already existed before this
	// merge is re-pointed at the newly found path, so re-scanning
	// heals entries whose stored path no longer opens (e.g. a
	// content URI from before a reinstall). Name-keyed metadata
	// (favorite/display name/cover/collections) is unaffected.
	MergeResult merge(std::vector<LibraryContentInfo> newEntries);

	void writeContent(FileIO&) const;
	bool readContent(MapIO&);

private:
	std::vector<LibraryContentInfo> entries;
};

}
