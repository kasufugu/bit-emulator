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
#include <emuframework/LibraryContent.hh>
#include <emuframework/Option.hh>
#include <unordered_map>
#include <unordered_set>
import imagine;

namespace EmuEx
{

using namespace IG;

constexpr SystemLogger log{"LibraryContent"};

namespace
{

// Duplicate key: display name with ASCII case folded and surrounding
// whitespace trimmed, so "Game", "game" and "Game " are one entry.
std::string normalizedNameKey(std::string_view name)
{
	while(!name.empty() && (name.front() == ' ' || name.front() == '\t'))
		name.remove_prefix(1);
	while(!name.empty() && (name.back() == ' ' || name.back() == '\t'))
		name.remove_suffix(1);
	std::string key;
	key.reserve(name.size());
	for(char c : name)
		key += (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
	return key;
}

bool nameLess(const LibraryContentInfo &a, const LibraryContentInfo &b)
{
	return normalizedNameKey(a.name) < normalizedNameKey(b.name);
}

} // namespace

LibraryContent::MergeResult LibraryContent::merge(
	std::vector<LibraryContentInfo> newEntries)
{
	MergeResult result;
	// normalized name -> index, for entries that existed before
	// this merge; only those get re-pointed on a same-name hit,
	// so duplicates inside one scan keep the first one found
	std::unordered_map<std::string, size_t> existingByName;
	std::unordered_set<std::string> nameKeys;
	std::unordered_set<std::string> paths;
	existingByName.reserve(entries.size());
	nameKeys.reserve(entries.size() + newEntries.size());
	paths.reserve(entries.size() + newEntries.size());
	for(size_t i = 0; i < entries.size(); i++)
	{
		auto key = normalizedNameKey(entries[i].name);
		existingByName.try_emplace(key, i);
		nameKeys.emplace(std::move(key));
		paths.emplace(entries[i].path);
	}
	for(auto &e : newEntries)
	{
		if(e.path.empty() || e.name.empty())
			continue;
		if(paths.contains(std::string{e.path}))
		{
			result.duplicates++;
			continue;
		}
		auto key = normalizedNameKey(e.name);
		if(nameKeys.contains(key))
		{
			result.duplicates++;
			// same game found again at a new path: re-point the
			// existing entry (its name, and thus its name-keyed
			// metadata, stays as it was)
			if(auto it = existingByName.find(key);
				it != existingByName.end())
			{
				auto &existing = entries[it->second];
				paths.erase(std::string{existing.path});
				existing.path = e.path;
				paths.emplace(existing.path);
				result.repointed++;
			}
			continue;
		}
		nameKeys.emplace(std::move(key));
		paths.emplace(e.path);
		if(!result.added)
			result.firstAdded = e;
		entries.emplace_back(std::move(e));
		result.added++;
	}
	if(result.added)
		std::stable_sort(entries.begin(), entries.end(), nameLess);
	log.info("library merge: +{} ({} duplicates, {} repointed), total {}",
		result.added, result.duplicates, result.repointed,
		entries.size());
	return result;
}

bool LibraryContent::remove(std::string_view path)
{
	auto oldSize = entries.size();
	std::erase_if(entries, [path](const LibraryContentInfo &e)
	{
		return e.path == path;
	});
	if(entries.size() == oldSize)
		return false;
	log.info("removed {} from library, total {}", path, entries.size());
	return true;
}

void LibraryContent::writeContent(FileIO& io) const
{
	for(const auto &e : entries)
	{
		auto size = 4 + e.path.size() + e.name.size();
		writeOptionValueHeader(io, CFGKEY_LIBRARY_CONTENT, uint16_t(size));
		io.put(uint16_t(e.path.size()));
		io.write(e.path.data(), e.path.size());
		io.put(uint16_t(e.name.size()));
		io.write(e.name.data(), e.name.size());
	}
}

bool LibraryContent::readContent(MapIO& io)
{
	FS::PathString path;
	FS::FileString name;
	if(readSizedData<uint16_t>(io, path) == -1 ||
		readSizedData<uint16_t>(io, name) == -1)
	{
		log.error("error reading library entry");
		return false;
	}
	if(path.empty() || name.empty())
		return true;
	entries.push_back({path, name});
	return true;
}

}
