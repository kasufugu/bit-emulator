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

#include <emuframework/BackupFolder.hh>
#include <emuframework/EmuApp.hh>
#include <emuframework/FilePicker.hh>
import imagine;
import std;

namespace EmuEx
{

constexpr SystemLogger log{"BackupFolder"};

bool isProAppPackage()
{
	static int cached{-1};
	if(cached >= 0)
		return cached;
	cached = 0;
	if(FILE *f = std::fopen("/proc/self/cmdline", "rb"))
	{
		char buff[256]{};
		size_t n = std::fread(buff, 1, sizeof(buff) - 1, f);
		std::fclose(f);
		if(n)
		{
			std::string_view name{buff, std::strlen(buff)};
			if(auto colon = name.find(':'); colon != std::string_view::npos)
				name = name.substr(0, colon);
			cached = name.ends_with("pro.android");
		}
	}
	return cached;
}

namespace
{

bool isBackupName(std::string_view name)
{
	return name.find(".bak-") != std::string_view::npos;
}

// Diagnostic log: append + flush per line, so if the process dies during
// backup the last completed step is on disk. Plain path only (app media
// folder), never a content:// URI, so logging itself cannot hit SAF.
std::string diagLogPath;

void diagLog(std::string_view msg)
{
	if(diagLogPath.empty())
		return;
	if(auto *f = std::fopen(diagLogPath.c_str(), "a"))
	{
		std::fwrite(msg.data(), 1, msg.size(), f);
		std::fputc('\n', f);
		std::fflush(f);
		std::fclose(f);
	}
}

bool hasExt(std::string_view name, std::string_view ext)
{
	return ext.size() && name.size() > ext.size() && name.ends_with(ext);
}

// Save-state file naming is per-system and the slot is not always in
// the extension, so matching stateFilenameExt() alone misses manual
// states (the v5 bug: only the autosave "<game>.fcs" backuped on NES,
// manual "<game>.fc0" .. ".fc9" did not). Shapes in the tree:
//   NES:        "<game>.fc<slot>"        slot: 's' auto, '0'-'9'
//   GBA:        "<game><slot>.sgm"       slot: 'a' auto, '0'-'9'
//   GBC/PS/N64/2600/MSX/NEO/Snes9x/MD:
//               "<game>.0<slot><ext>"    slot: 'A'/'a' auto, '0'-'9'
//               ext: .gqs/.sta/.frz/.s96/.gp (not always stateExt)
//   Mednafen (PCE/Saturn/Lynx/NGP/Swan):
//               "<game>.nc<slot>" or "<game>.<md5>.nc<slot>"
//               slot: 'q'/'a' auto, '0'-'9'
//   C64:        "<game>.<slot><ext>"     ext: .vsf variants
//   autosave:   "<game><stateExt>"       (stateFilename(name) form)
// State thumbnails are a sidecar named "<state file>.thumb"
// (StateThumbnail.cc), so every shape above also counts with a
// trailing ".thumb". Returns the game name a root-level save/state
// file belongs to, or empty if the file is not a backup target.
bool isSlotChar(char c)
{
	return (c >= '0' && c <= '9') || c == 'a' || c == 'A' ||
		c == 'q' || c == 's';
}

std::string backupGameNameForRootFile(std::string_view name,
	std::string_view stateExt)
{
	// backup memory, per system:
	//   NES: .sav / .fds.sav, GBC: .sav + .rtc, GBA: .sav,
	//   N64: .srm (SRAM+EEPROM+FlashRAM in one SAVE_RAM file),
	//   PS: .srm (per-game memory card),
	//   PCE: .sav, Saturn: .bkr (backup RAM) / .bcr (backup cart) /
	//        .arp (Action Replay cart) / .seep (ST-V EEPROM) /
	//        .smpc (RTC). Mednafen systems (PCE/Saturn) insert the
	//        game MD5 by default: "<game>.<32 hex><ext>".
	// PS shared/custom memory cards (pcsx-card1.mcd, memcards/*.mcd,
	// pcsx-card2.mcd) are not per-game files and are not covered here.
	for(auto ext : {std::string_view{".fds.sav"},
		std::string_view{".sav"}, std::string_view{".srm"},
		std::string_view{".rtc"}, std::string_view{".bkr"},
		std::string_view{".bcr"}, std::string_view{".arp"},
		std::string_view{".seep"}, std::string_view{".smpc"}})
	{
		if(!hasExt(name, ext))
			continue;
		auto base = name.substr(0, name.size() - ext.size());
		// Mednafen MD5 infix: "<game>.<32 hex>"
		if(base.size() > 33 && base[base.size() - 33] == '.')
		{
			bool hex = true;
			for(size_t i = base.size() - 32; i < base.size(); i++)
			{
				char c = base[i];
				if(!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
					(c >= 'A' && c <= 'F')))
					hex = false;
			}
			if(hex)
				base = base.substr(0, base.size() - 33);
		}
		if(base.size())
			return std::string{base};
	}
	// state thumbnail sidecar: strip and match the state file itself
	if(hasExt(name, ".thumb"))
		name = name.substr(0, name.size() - 6);
	auto stripSuffix = [&](size_t suffixSize) -> std::string
	{
		if(name.size() <= suffixSize)
			return {};
		return std::string{name.substr(0, name.size() - suffixSize)};
	};
	// Mednafen with MD5: ".<32 hex>.nc<slot>"
	if(name.size() > 37 && name[name.size() - 37] == '.' &&
		name.substr(name.size() - 4, 3) == ".nc" &&
		isSlotChar(name.back()))
	{
		bool hex = true;
		for(size_t i = name.size() - 36; i < name.size() - 4; i++)
		{
			char c = name[i];
			if(!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
				(c >= 'A' && c <= 'F')))
				hex = false;
		}
		if(hex)
			return stripSuffix(37);
	}
	// "<game>.0<slot><ext>"
	for(auto ext : {stateExt, std::string_view{".gqs"},
		std::string_view{".sta"}, std::string_view{".gp"},
		std::string_view{".frz"}, std::string_view{".s96"}})
	{
		if(hasExt(name, ext) && name.size() > ext.size() + 3 &&
			name[name.size() - ext.size() - 3] == '.' &&
			name[name.size() - ext.size() - 2] == '0' &&
			isSlotChar(name[name.size() - ext.size() - 1]))
			return stripSuffix(ext.size() + 3);
	}
	// C64: "<game>.<slot><ext>"
	if(stateExt.size() && hasExt(name, stateExt) &&
		name.size() > stateExt.size() + 2 &&
		name[name.size() - stateExt.size() - 2] == '.' &&
		isSlotChar(name[name.size() - stateExt.size() - 1]))
		return stripSuffix(stateExt.size() + 2);
	// NES ".fc<slot>", Mednafen ".nc<slot>"
	if(name.size() > 4 && name[name.size() - 4] == '.' &&
		(name[name.size() - 3] == 'f' || name[name.size() - 3] == 'n') &&
		name[name.size() - 2] == 'c' && isSlotChar(name.back()))
		return stripSuffix(4);
	// GBA "<game><slot>.sgm"
	if(hasExt(name, ".sgm") && name.size() > 5 &&
		isSlotChar(name[name.size() - 5]))
		return stripSuffix(5);
	// autosave / generic "<game><stateExt>"
	if(hasExt(name, stateExt))
		return stripSuffix(stateExt.size());
	// generic slot-in-extension: stateExt with its last character
	// replaced by the slot character (e.g. ".fcs" -> ".fc0")
	if(stateExt.size() >= 2 && name.size() > stateExt.size() &&
		name.substr(name.size() - stateExt.size(),
			stateExt.size() - 1) ==
			stateExt.substr(0, stateExt.size() - 1) &&
		isSlotChar(name.back()))
		return stripSuffix(stateExt.size());
	return {};
}

// rel path (using '/' separators) -> full path/URI. `verified` means
// the file was found by name in a listing of a folder whose own
// existence was verified in its parent listing, chained back to a
// trusted root (the user-selected backup folder, or the local save
// folder listing). Only verified destination files may be skipped as
// identical: an unverified URI can point at a duplicate or trashed
// cloud folder that stays listable/readable while the visible folder
// is empty, which is how Back Up once reported "all skipped" and
// wrote nowhere the user could see.
struct FileEntry
{
	std::string uri;
	bool verified = false;
};
using FileMap = std::map<std::string, FileEntry>;

void walkDir(ApplicationContext ctx, const std::string &dirUri, const std::string &relPrefix,
	FileMap &out, int depth = 0, bool rootVerified = false)
{
	if(depth > 6 || dirUri.empty())
		return;
	struct WalkState
	{
		ApplicationContext ctx;
		const std::string *relPrefix;
		FileMap *out;
		int depth;
		bool rootVerified;
	} state{ctx, &relPrefix, &out, depth, rootVerified};
	// {.test = true}: a missing directory (first backup, no autosave or
	// screenshot folder yet) must list as empty. Without it,
	// forEachInDirectoryUri throws ENOENT, which escaped the detached
	// worker thread in v1 and terminated the app on the first Backup Now.
	diagLog(std::format("walkDir begin depth:{} {}", depth, dirUri));
	try
	{
		ctx.forEachInDirectoryUri(dirUri.c_str(),
			[&state](const FS::directory_entry &e)
			{
				std::string name{e.name()};
				if(name.empty() || name.starts_with('.') || isBackupName(name))
					return true;
				std::string rel = state.relPrefix->empty() ? name : *state.relPrefix + "/" + name;
				if(e.type() == FS::file_type::directory)
					// child folder proven by this listing; the
					// chain stays verified only if this folder was
					walkDir(state.ctx, std::string{e.path()}, rel, *state.out,
						state.depth + 1, state.rootVerified);
				else if(e.type() == FS::file_type::regular)
					state.out->try_emplace(rel,
						FileEntry{std::string{e.path()}, state.rootVerified});
				return true;
			}, {.test = true});
	}
	catch(std::exception &err)
	{
		log.error("error listing {}:{}", dirUri, err.what());
		diagLog(std::format("walkDir exception {}: {}", dirUri, err.what()));
	}
	diagLog(std::format("walkDir end {}", dirUri));
}

std::string joinRel(const std::string &base, const std::string &rel)
{
	// rel components are plain file names; uriString encodes each component
	std::string uri = base;
	size_t pos = 0;
	while(pos < rel.size())
	{
		auto slash = rel.find('/', pos);
		auto comp = rel.substr(pos, slash == std::string::npos ? slash : slash - pos);
		if(comp.size())
			uri = std::string{FS::uriString(uri, comp)};
		if(slash == std::string::npos)
			break;
		pos = slash + 1;
	}
	return uri;
}

// SAF providers with opaque document IDs (Google Drive) do not address
// children by string concatenation: "<parentDocId>%2F<name>" is a made-up
// ID that lists as empty and cannot be created under. The only reliable
// route is one level at a time: list the parent, find the child by name
// to get its real document URI, and create it in the parent when missing
// (then list again to learn the new folder's real URI). Path-based
// providers (external storage) and plain paths work the same way, since
// their listings also return real child paths.
std::optional<std::string> findChild(ApplicationContext ctx,
	const std::string &parent, std::string_view name, bool wantDir,
	bool *listedOk = nullptr)
{
	if(listedOk)
		*listedOk = false;
	std::optional<std::string> found;
	std::optional<std::string> nameOnlyMatch;
	int matches = 0;
	int entries = 0;
	std::string childNames;
	// single-pointer capture: DirectoryEntryDelegate has 24-byte inline
	// storage, capturing everything by reference does not fit
	struct FindState
	{
		std::optional<std::string> *found;
		std::optional<std::string> *nameOnlyMatch;
		int *matches;
		int *entries;
		std::string *childNames;
		std::string_view name;
		bool wantDir;
	} state{&found, &nameOnlyMatch, &matches, &entries, &childNames,
		name, wantDir};
	try
	{
		bool listed = ctx.forEachInDirectoryUri(parent.c_str(),
			[&state](const FS::directory_entry &e)
			{
				(*state.entries)++;
				if(state.childNames->size() < 512)
				{
					if(state.childNames->size())
						*state.childNames += ",";
					*state.childNames += e.name();
					*state.childNames +=
						e.type() == FS::file_type::directory ? "/" : "";
				}
				if(e.name() == state.name)
				{
					bool isDir = e.type() == FS::file_type::directory;
					if(isDir == state.wantDir)
					{
						(*state.matches)++;
						if(!*state.found)
							*state.found = std::string{e.path()};
					}
					else if(!*state.nameOnlyMatch)
						*state.nameOnlyMatch = std::string{e.path()};
				}
				return true;
			}, {.test = true});
		if(listedOk)
			*listedOk = listed;
	}
	catch(std::exception &err)
	{
		log.error("error listing {}:{}", parent, err.what());
		diagLog(std::format("findChild exception parent:{} name:{}: {}",
			parent, name, err.what()));
	}
	diagLog(std::format("findChild name:{} wantDir:{} entries:{} matches:{} children:[{}]",
		name, wantDir, entries, matches, childNames));
	if(matches > 1)
		diagLog(std::format("findChild {} duplicate {} entries named {} in {}, using first",
			matches, wantDir ? "dir" : "file", name, parent));
	if(!found && nameOnlyMatch)
	{
		// The name exists but the provider reported the wrong type
		// (Google Drive folders have been seen with a non-directory
		// MIME type). Using it beats creating a duplicate every run;
		// if it really is the wrong kind of document, the operations
		// on it fail visibly instead of silently multiplying entries.
		diagLog(std::format("findChild type mismatch for {} in {}, using name match",
			name, parent));
		found = nameOnlyMatch;
	}
	return found;
}

// Resolved child directories for this process, keyed by parent + name.
// The cache exists because cloud listings can lag behind creation, and
// every miss used to create another duplicate folder on device. But a
// cached URI must not be trusted blindly: if the user deletes the
// folder in Drive while the app process stays alive, the trashed
// folder stays listable and writable through its document URI, so
// trusting the cache wrote the whole backup into the trash and the
// visible backup folder never got the folder back (v20 Auto Backup).
// A cache hit is therefore verified against the parent listing: the
// child must still be listed under its name. The one exception is a
// folder this process created moments ago, whose listing may not have
// caught up yet; that gets a short grace period before a missing
// listing entry is taken as a deletion.
struct ResolvedDir
{
	std::string uri;
	std::chrono::steady_clock::time_point resolvedAt;
	bool createdByUs = false;
};
std::map<std::string, ResolvedDir> resolvedDirCache;
constexpr auto resolvedDirCreateGrace = std::chrono::seconds(15);

struct ResolvedChildDir
{
	std::string uri;
	// true only when the child was found by name in the parent
	// listing during this call. A created folder, a cache entry kept
	// because the parent could not be listed, and a just-created
	// folder inside the listing-lag grace period are all unverified:
	// their URI may not be the folder visible under the parent.
	bool verifiedInParent = false;
};

// Real URI of child directory `name` under `parent`, creating it when
// `create` is set. Empty uri when it does not exist and was not
// created, or when creation failed.
ResolvedChildDir resolveChildDirEx(ApplicationContext ctx,
	const std::string &parent, const std::string &name, bool create)
{
	auto cacheKey = parent + "\n" + name;
	if(auto it = resolvedDirCache.find(cacheKey);
		it != resolvedDirCache.end())
	{
		bool listed = false;
		if(auto found = findChild(ctx, parent, name, true, &listed))
		{
			diagLog(std::format("resolveChildDir cache verified {}/{}",
				parent, name));
			it->second = {*found, std::chrono::steady_clock::now(), false};
			return {*found, true};
		}
		if(!listed)
		{
			// parent cannot be listed right now; that proves
			// nothing about the child, keep the cached URI
			diagLog(std::format(
				"resolveChildDir cache kept, parent unlistable {}/{}",
				parent, name));
			return {it->second.uri, false};
		}
		if(it->second.createdByUs &&
			std::chrono::steady_clock::now() - it->second.resolvedAt <
				resolvedDirCreateGrace)
		{
			diagLog(std::format(
				"resolveChildDir cache kept, listing lag grace {}/{}",
				parent, name));
			return {it->second.uri, false};
		}
		// listed parent no longer contains the child: it was
		// deleted (or moved) outside the app. Drop the stale URI
		// and fall through to name resolution / re-creation.
		diagLog(std::format(
			"resolveChildDir cache stale, child missing {}/{}",
			parent, name));
		resolvedDirCache.erase(it);
	}
	if(auto found = findChild(ctx, parent, name, true))
	{
		diagLog(std::format("resolveChildDir found {}/{}", parent, name));
		resolvedDirCache[cacheKey] =
			{*found, std::chrono::steady_clock::now(), false};
		return {*found, true};
	}
	if(!create)
	{
		diagLog(std::format("resolveChildDir missing {}/{}", parent, name));
		return {};
	}
	diagLog(std::format("resolveChildDir create {}/{}", parent, name));
	std::string created;
	try
	{
		// Keep the URI the provider assigned. The old route created the
		// folder and then re-listed the parent to learn its URI, but a
		// cloud listing can lag behind creation: the folder was not
		// found, the run failed, and the next run created another
		// duplicate (five FC-NES folders on device).
		created = ctx.createChildDirectoryUri(parent.c_str(), name.c_str());
	}
	catch(std::exception &err)
	{
		log.error("error creating {}/{}:{}", parent, name, err.what());
		diagLog(std::format("resolveChildDir create exception {}/{}: {}",
			parent, name, err.what()));
	}
	diagLog(std::format("resolveChildDir create returned uri:{}",
		created.size() > 0));
	if(created.size())
	{
		resolvedDirCache[cacheKey] =
			{created, std::chrono::steady_clock::now(), true};
		return {created, false};
	}
	// creation reported failure; it may still have happened (or a
	// duplicate from an earlier run may have become visible), so look
	// once more before giving up
	if(auto found = findChild(ctx, parent, name, true))
	{
		diagLog(std::format("resolveChildDir created {}/{}", parent, name));
		resolvedDirCache[cacheKey] =
			{*found, std::chrono::steady_clock::now(), false};
		return {*found, true};
	}
	diagLog(std::format("resolveChildDir create failed {}/{}", parent, name));
	return {};
}


std::string resolveChildDir(ApplicationContext ctx, const std::string &parent,
	const std::string &name, bool create)
{
	return resolveChildDirEx(ctx, parent, name, create).uri;
}

// Resolve the directory part of `rel` (all components except the last)
// under `base`, one level at a time. Empty string on failure.
std::string resolveRelDirs(ApplicationContext ctx, const std::string &base,
	const std::string &rel, bool create)
{
	std::string uri = base;
	size_t pos = 0;
	while(true)
	{
		auto slash = rel.find('/', pos);
		if(slash == std::string::npos)
			break;
		auto comp = rel.substr(pos, slash - pos);
		if(comp.size())
		{
			uri = resolveChildDir(ctx, uri, comp, create);
			if(uri.empty())
				return {};
		}
		pos = slash + 1;
	}
	return uri;
}

uint64_t hashBuffer(std::span<const uint8_t> data)
{
	uint64_t h = 1469598103934665603ull;
	for(auto b : data)
	{
		h ^= b;
		h *= 1099511628211ull;
	}
	return h;
}

bool readFile(ApplicationContext ctx, const std::string &uri, std::vector<uint8_t> &out)
{
	// Stream the file instead of FileUtils::bufferFromUri: that mmaps the
	// fd (PosixIO::releaseBuffer), which SAF providers (Drive etc.) may
	// not support, and it trusts fd size. A plain read loop works on any
	// provider and bounds memory.
	diagLog(std::format("readFile begin {}", uri));
	out.clear();
	try
	{
		auto file = ctx.openFileUri(uri.c_str(), {.read = true, .test = true});
		if(!file)
		{
			diagLog(std::format("readFile open failed {}", uri));
			return false;
		}
		constexpr size_t maxSize = 64 * 1024 * 1024;
		std::array<uint8_t, 64 * 1024> chunk;
		while(true)
		{
			auto result = file.read(std::span<uint8_t>{chunk});
			if(result.bytes < 0)
			{
				diagLog(std::format("readFile read error {} after {} bytes", uri, out.size()));
				return false;
			}
			if(result.bytes == 0)
				break;
			out.insert(out.end(), chunk.begin(), chunk.begin() + result.bytes);
			if(out.size() > maxSize)
			{
				diagLog(std::format("readFile too large {}", uri));
				return false;
			}
		}
		diagLog(std::format("readFile end {} {} bytes", uri, out.size()));
		return true;
	}
	catch(std::exception &err)
	{
		log.error("error reading {}:{}", uri, err.what());
		diagLog(std::format("readFile exception {}: {}", uri, err.what()));
		return false;
	}
}

bool writeFile(ApplicationContext ctx, const std::string &base, const std::string &rel,
	std::span<const uint8_t> data)
{
	diagLog(std::format("writeFile begin {}/{} {} bytes", base, rel, data.size()));
	if(data.empty())
		diagLog(std::format("writeFile warning: writing 0 bytes to {}/{}", base, rel));
	try
	{
		auto parent = resolveRelDirs(ctx, base, rel, true);
		if(parent.empty())
		{
			diagLog(std::format("writeFile parent resolve failed {}/{}", base, rel));
			return false;
		}
		auto slash = rel.rfind('/');
		std::string name = slash == std::string::npos ? rel : rel.substr(slash + 1);
		// Overwrite the existing file through its real document URI.
		// Opening "<parent>%2F<name>" on an opaque-ID provider (Drive)
		// misses the existing file and the create fallback would make
		// a duplicate instead of replacing it. When the file does not
		// exist yet, create it in the parent and keep the URI the
		// provider assigned, for the same reason.
		auto existing = findChild(ctx, parent, name, false);
		std::string uri;
		if(existing)
			uri = *existing;
		else if(isUri(parent))
		{
			uri = ctx.createChildFileUri(parent.c_str(), name.c_str());
			diagLog(std::format("writeFile create returned uri:{}",
				uri.size() > 0));
			if(uri.empty())
			{
				// creation may still have happened; look once more
				// before falling back to the joined URI, whose open
				// would create yet another duplicate
				if(auto found = findChild(ctx, parent, name, false))
					uri = *found;
			}
		}
		if(uri.empty())
			uri = std::string{FS::uriString(parent, name)};
		diagLog(std::format("writeFile write {} existing:{} {} bytes",
			uri, existing.has_value(), data.size()));
		// Write through the platform stream API, not a detached fd:
		// cloud providers upload when the stream closes, and the fd
		// route left Drive files at 0 bytes on device.
		if(!ctx.writeFileUri(uri.c_str(), data))
		{
			diagLog(std::format("writeFile write failed {}", uri));
			return false;
		}
		// Verify what actually landed. A provider may report the size
		// with a lag, so retry briefly before calling it an error;
		// a real 0-byte result must surface as an error (and in the
		// result toast), not as a successful send.
		int64_t verifiedSize = -1;
		for(int attempt = 0; attempt < 3; attempt++)
		{
			verifiedSize = ctx.fileUriSize(uri.c_str());
			if(verifiedSize == int64_t(data.size()))
				break;
			if(attempt < 2)
				std::this_thread::sleep_for(std::chrono::milliseconds(300));
		}
		diagLog(std::format("writeFile verify {} wrote:{} size:{}",
			uri, data.size(), verifiedSize));
		if(verifiedSize >= 0 && verifiedSize != int64_t(data.size()))
		{
			diagLog(std::format(
				"writeFile size mismatch {} wrote:{} size:{} (provider lag or lost write)",
				uri, data.size(), verifiedSize));
			return false;
		}
		diagLog(std::format("writeFile end {}", uri));
		return true;
	}
	catch(std::exception &err)
	{
		log.error("error writing {}/{}:{}", base, rel, err.what());
		diagLog(std::format("writeFile exception {}/{}: {}", base, rel, err.what()));
		return false;
	}
}

std::string backupSuffix(ApplicationContext ctx)
{
	try
	{
		return ".bak-" + ctx.formatDateAndTimeAsFilename(WallClock::now());
	}
	catch(std::exception &err)
	{
		log.error("error formatting backup suffix:{}", err.what());
		return ".bak-unknown";
	}
}

// Create a plain-path directory and any missing parents. Used for the
// local save root before the content (ROM) folder has ever been set:
// captureBackupFolderJob() then resolves to the fallback app saves
// folder, which nothing has created yet (it is normally created when a
// game loads). Restore into a not-yet-created folder must work -- that
// is exactly the fresh-install migration case -- instead of failing
// every game with "Save folder is not accessible" (v18 device log).
// SAF URIs are left alone: a configured folder that cannot be listed
// is a real access problem (permission lost) and stays an error.
bool ensurePlainDir(const std::string &path)
{
	if(path.empty() || isUri(path))
		return false;
	try
	{
		std::string prefix;
		size_t pos = 0;
		if(path.starts_with('/'))
		{
			prefix = "/";
			pos = 1;
		}
		while(pos < path.size())
		{
			auto slash = path.find('/', pos);
			auto comp = path.substr(pos,
				slash == std::string::npos ? slash : slash - pos);
			if(comp.size())
			{
				if(prefix.size() && !prefix.ends_with('/'))
					prefix += '/';
				prefix += comp;
				FS::create_directory(prefix.c_str());
			}
			if(slash == std::string::npos)
				break;
			pos = slash + 1;
		}
		bool exists = FS::exists(path.c_str());
		diagLog(std::format("ensurePlainDir {} -> {}", path, exists));
		return exists;
	}
	catch(std::exception &err)
	{
		diagLog(std::format("ensurePlainDir exception {}: {}", path, err.what()));
		return false;
	}
}

bool uriExists(ApplicationContext ctx, const std::string &uri)
{
	try
	{
		bool exists = ctx.fileUriExists(uri.c_str());
		diagLog(std::format("uriExists {} -> {}", uri, exists));
		return exists;
	}
	catch(std::exception &err)
	{
		log.error("error checking {}:{}", uri, err.what());
		diagLog(std::format("uriExists exception {}: {}", uri, err.what()));
		return false;
	}
}

// Form of a stored path/URI for the diagnostic log, without document IDs
// (which can embed account/folder identifiers): plain path, or content
// URI with its authority and whether it carries /tree/ and /document/.
std::string uriForm(const std::string &uri)
{
	if(!isUri(uri))
		return "plain-path";
	std::string form = "content-uri";
	auto schemeEnd = uri.find("://");
	if(schemeEnd != std::string::npos)
	{
		auto authEnd = uri.find('/', schemeEnd + 3);
		form += " authority:" + uri.substr(schemeEnd + 3,
			authEnd == std::string::npos ? authEnd : authEnd - schemeEnd - 3);
	}
	form += uri.find("/tree/") != std::string::npos ? " tree" : " no-tree";
	form += uri.find("/document/") != std::string::npos ? " document" : " no-document";
	return form;
}

// Persisted remote-root cache: one tab-separated entry per line
// (backupFolderPath, shortSystemName, contentName, remoteRootUri)
std::string cachedRemoteRootFor(const std::string &cache,
	const std::string &backupFolderPath, const std::string &shortSystemName,
	const std::string &contentName)
{
	size_t linePos = 0;
	while(linePos < cache.size())
	{
		auto lineEnd = cache.find('\n', linePos);
		auto line = std::string_view{cache}.substr(linePos,
			lineEnd == std::string::npos ? lineEnd : lineEnd - linePos);
		std::array<std::string_view, 4> fields;
		size_t pos = 0;
		bool ok = true;
		for(size_t i = 0; i < fields.size(); i++)
		{
			auto tab = line.find('\t', pos);
			if(i + 1 < fields.size() && tab == std::string_view::npos)
			{
				ok = false;
				break;
			}
			fields[i] = line.substr(pos,
				tab == std::string_view::npos ? tab : tab - pos);
			pos = tab == std::string_view::npos ? line.size() : tab + 1;
		}
		if(ok && fields[0] == backupFolderPath &&
			fields[1] == shortSystemName && fields[2] == contentName)
			return std::string{fields[3]};
		if(lineEnd == std::string::npos)
			break;
		linePos = lineEnd + 1;
	}
	return {};
}

std::string mergeRemoteRootCache(const std::string &cache,
	const BackupFolderJob &job,
	const std::vector<std::pair<std::string, std::string>> &resolved)
{
	if(resolved.empty())
		return cache;
	std::string merged;
	size_t linePos = 0;
	while(linePos < cache.size())
	{
		auto lineEnd = cache.find('\n', linePos);
		auto line = cache.substr(linePos,
			lineEnd == std::string::npos ? lineEnd : lineEnd - linePos);
		bool replaced = false;
		for(auto &[contentName, root] : resolved)
		{
			auto prefix = job.backupFolderPath + "\t" + job.shortSystemName +
				"\t" + contentName + "\t";
			if(line.starts_with(prefix))
				replaced = true;
		}
		if(line.size() && !replaced)
			merged += line + "\n";
		if(lineEnd == std::string::npos)
			break;
		linePos = lineEnd + 1;
	}
	for(auto &[contentName, root] : resolved)
	{
		merged += job.backupFolderPath + "\t" + job.shortSystemName + "\t" +
			contentName + "\t" + root + "\n";
	}
	return merged;
}

// Can this directory actually be listed? This is the accessibility test
// that matters for backup. fileUriExists() alone is not reliable for SAF
// folders: it queries the document URI for its document ID, and some
// providers (Drive in particular) answer that query with an empty
// cursor or an exception even though listing/creating inside the folder
// works fine. v3 gated backup on uriExists() and reported a perfectly
// usable cloud folder as "not accessible" on device.
bool probeDirListable(ApplicationContext ctx, const std::string &uri,
	std::string_view label)
{
	int entries = 0;
	bool listed = false;
	try
	{
		listed = ctx.forEachInDirectoryUri(uri.c_str(),
			[&](const FS::directory_entry &)
			{
				entries++;
				return true;
			}, {.test = true});
	}
	catch(std::exception &err)
	{
		log.error("error probing {} {}:{}", label, uri, err.what());
		diagLog(std::format("probe {} exception {}: {}", label, uri, err.what()));
	}
	diagLog(std::format("probe {} listed:{} entries:{} form:{} uri:{}",
		label, listed, entries, uriForm(uri), uri));
	return listed;
}

BackupFolderResult runBackupOne(const BackupFolderJob &job, bool dryRun,
	bool allowLocalOverwrite, BackupDirection direction,
	const ResolvedChildDir &resolvedSystemDir = {})
{
	BackupFolderResult result;
	auto ctx = job.ctx;
	diagLogPath = job.logPath;
	diagLog(std::format("runBackup begin dryRun:{} allowLocalOverwrite:{} direction:{} content:{} backupFolder:{} saveRoot:{} screenshotRoot:{}",
		dryRun, allowLocalOverwrite, int(direction), job.contentName,
		job.backupFolderPath, job.saveRoot, job.screenshotRoot));
	if(job.backupFolderPath.empty())
	{
		result.error = "No backup folder selected";
		return result;
	}
	if(job.saveRoot.empty())
	{
		result.error = "No save folder";
		return result;
	}
	// Accessibility is judged by what backup actually needs to do (list
	// the folder, create the per-game subfolder one level at a time),
	// not by a document-ID query: see probeDirListable() and
	// resolveChildDir(). uriExists() is only logged as a diagnostic
	// signal here. On Drive the old string-concatenated remote root
	// ("<syncDocId>%2FFC-NES%2F<game>") is a made-up document ID:
	// creating under it silently failed and the existence check then
	// reported the whole backup folder as "not accessible", even though
	// listing the selected folder worked.
	diagLog(std::format("runBackup check backup folder form:{}",
		uriForm(job.backupFolderPath)));
	bool backupFolderExists = uriExists(ctx, job.backupFolderPath);
	bool backupFolderListable = probeDirListable(ctx, job.backupFolderPath,
		"backup-folder");
	// remote root: <backupFolder>/<shortSystemName>/<contentName>,
	// resolved level by level to real document URIs. In a dry run
	// nothing is created; a missing remote root simply means the
	// remote side is empty.
	std::string remoteRoot;
	auto cachedRoot = cachedRemoteRootFor(job.remoteRootCache,
		job.backupFolderPath, job.shortSystemName, job.contentName);
	// Prefer resolving by name under the folder the user actually
	// selected. The persisted cache can point at a duplicate system
	// folder left over from early cloud-listing-lag runs: it stays
	// listable and full of identical files even after the user empties
	// the visible backup folder, so trusting it made Back Up report
	// "all skipped" and write nowhere the user could see. The cache is
	// only a fallback for when name resolution fails (listing lag
	// right after creation).
	std::string systemDir;
	// Identical-file skipping is only allowed when the whole chain
	// backup folder -> system folder -> game folder was verified by
	// name in each parent listing during this run (see FileEntry).
	// A created folder, a listing-lag cache entry, or the persisted
	// cached-root fallback below leaves this false and every file is
	// copied, exactly as before skipping was reintroduced.
	bool remoteRootVerified = false;
	{
		auto systemResolved = resolvedSystemDir.uri.size()
			? resolvedSystemDir
			: resolveChildDirEx(ctx, job.backupFolderPath,
				job.shortSystemName, !dryRun && direction != BackupDirection::Restore);
		systemDir = systemResolved.uri;
		if(systemDir.size())
		{
			auto gameResolved = resolveChildDirEx(ctx, systemDir,
				job.contentName, !dryRun && direction != BackupDirection::Restore);
			remoteRoot = gameResolved.uri;
			remoteRootVerified = systemResolved.verifiedInParent &&
				gameResolved.verifiedInParent;
		}
		if(remoteRoot.size())
			diagLog(std::format(
				"runBackup using name-resolved remote root verified:{}",
				remoteRootVerified));
	}
	if(remoteRoot.empty() && cachedRoot.size() &&
		probeDirListable(ctx, cachedRoot, "cached-remote-root"))
	{
		// A listable cached root is not proof it is still the
		// visible folder: a folder deleted in Drive stays listable
		// in the trash through its document URI. Only fall back to
		// it when the parent listing cannot prove the child is
		// gone (listing failure / lag right after creation). If
		// the system folder lists fine and the game folder is not
		// in it, the user deleted it; do not resurrect the trash
		// copy. Same for a missing system folder under a listable
		// backup folder.
		bool childProvenGone = false;
		if(systemDir.size())
		{
			bool listed = false;
			childProvenGone =
				!findChild(ctx, systemDir, job.contentName, true, &listed) &&
				listed;
		}
		else
		{
			bool listed = false;
			childProvenGone = !findChild(ctx, job.backupFolderPath,
				job.shortSystemName, true, &listed) && listed;
		}
		if(childProvenGone)
			diagLog("runBackup cached remote root rejected, folder deleted");
		else
		{
			remoteRoot = cachedRoot;
			diagLog("runBackup using cached remote root (name resolution failed)");
		}
	}
	if(remoteRoot.size())
		result.resolvedRemoteRoots.emplace_back(job.contentName, remoteRoot);
	diagLog(std::format(
		"runBackup remote root resolved:{} dryRun:{} backupFolderExists:{} backupFolderListable:{}",
		remoteRoot.size() > 0, dryRun, backupFolderExists,
		backupFolderListable));
	if(remoteRoot.empty() && !dryRun &&
		direction != BackupDirection::Restore)
	{
		result.error = "Backup folder is not accessible";
		result.backupFolderInaccessible = true;
		return result;
	}
	if(remoteRoot.empty() && dryRun && !backupFolderListable)
	{
		// plan run writes nothing, so it cannot prove access by
		// creating the remote root; if the folder cannot even be
		// listed, report it and let the UI offer re-selecting it
		result.error = "Backup folder is not accessible";
		result.backupFolderInaccessible = true;
		return result;
	}

	// collect local files
	diagLog("runBackup collect local");
	// A missing plain-path save root means "nothing saved yet" (fresh
	// install, content folder never set), not an access error: create
	// it so Restore has somewhere to write, and treat it as empty in
	// a dry-run plan. Same for the screenshot root.
	bool saveRootMissingPlain = !isUri(job.saveRoot) &&
		!FS::exists(job.saveRoot.c_str());
	if(saveRootMissingPlain && !dryRun)
		ensurePlainDir(job.saveRoot);
	if(job.screenshotRoot.size() && !dryRun &&
		!isUri(job.screenshotRoot) && !FS::exists(job.screenshotRoot.c_str()))
		ensurePlainDir(job.screenshotRoot);
	FileMap local;
	{
		bool listed = false;
		try
		{
			listed = ctx.forEachInDirectoryUri(job.saveRoot.c_str(),
				[&](const FS::directory_entry &e)
				{
					std::string name{e.name()};
					if(e.type() != FS::file_type::regular || isBackupName(name))
						return true;
					// backup memory (per-system ext, see
					// backupGameNameForRootFile), manual and
					// autosave states (slot naming is per-system,
					// see backupGameNameForRootFile) and their
					// "<state file>.thumb" thumbnails. The parsed
					// game name must match exactly so e.g. "Game 2"
					// files never backup under "Game".
					if(backupGameNameForRootFile(name, job.stateExt) ==
						job.contentName)
						// found by name in the save folder listing
						local.try_emplace(name,
							FileEntry{std::string{e.path()}, true});
					return true;
				}, {.test = true});
		}
		catch(std::exception &err)
		{
			log.error("error listing save folder {}:{}", job.saveRoot, err.what());
		}
		if(!listed && !saveRootMissingPlain && !uriExists(ctx, job.saveRoot))
		{
			result.error = "Save folder is not accessible";
			return result;
		}
		// Local subfolders (<root>/<contentName>/<sub>): collect
		// through the name-resolved chain when both levels verify
		// in their parent listings, so Restore may skip identical
		// files there too. Otherwise fall back to the joined path
		// with unverified entries, which are always copied.
		auto collectLocalSub = [&](const std::string &root,
			const std::string &sub)
		{
			auto gameDir = resolveChildDirEx(ctx, root,
				job.contentName, false);
			if(gameDir.uri.size())
			{
				auto subDir = resolveChildDirEx(ctx, gameDir.uri,
					sub, false);
				if(subDir.uri.size())
				{
					// collect through the resolved URI even
					// when unverified (joined paths list as
					// empty on opaque-ID providers); only the
					// skip permission depends on verification
					walkDir(ctx, subDir.uri, sub, local, 0,
						gameDir.verifiedInParent &&
							subDir.verifiedInParent);
					return;
				}
			}
			walkDir(ctx, joinRel(root, job.contentName + "/" + sub),
				sub, local);
		};
		// autosave slots: <saveRoot>/<contentName>/saves/**
		collectLocalSub(job.saveRoot, "saves");
		// screenshots: <screenshotDir>/<contentName>/screenshots/**
		if(job.screenshotRoot.size())
			collectLocalSub(job.screenshotRoot, "screenshots");
	}
	diagLog("runBackup collect remote");
	FileMap remote;
	walkDir(ctx, remoteRoot, "", remote, 0, remoteRootVerified);
	diagLog(std::format("runBackup collected local:{} remote:{}",
		local.size(), remote.size()));

	// Local write target as (real root, relative path): the content-name
	// level is part of the relative path so writeFile() resolves it
	// level by level instead of string-concatenating a document ID
	// (which breaks on opaque-ID providers, see resolveChildDir()).
	auto localTargetFor = [&](const std::string &rel)
		-> std::pair<std::string, std::string>
	{
		if(rel.starts_with("screenshots/"))
			return {job.screenshotRoot, job.contentName + "/" + rel};
		if(rel.starts_with("saves/"))
			return {job.saveRoot, job.contentName + "/" + rel};
		return {job.saveRoot, rel};
	};

	std::set<std::string> keys;
	for(auto &[k, v] : local) keys.insert(k);
	for(auto &[k, v] : remote) keys.insert(k);
	log.info("backup {}: {} local, {} remote", job.contentName, local.size(), remote.size());

	for(auto &rel : keys)
	{
		diagLog(std::format("runBackup file {}", rel));
		auto localIt = local.find(rel);
		auto remoteIt = remote.find(rel);
		if(localIt != local.end() && remoteIt == remote.end())
		{
			if(direction == BackupDirection::Restore)
			{
				// restore never deletes local-only files
				diagLog(std::format("runBackup decision local-only keep {}", rel));
				continue;
			}
			diagLog(std::format("runBackup decision local-only send {}", rel));
			if(dryRun)
				continue;
			std::vector<uint8_t> data;
			if(readFile(ctx, localIt->second.uri, data) &&
				writeFile(ctx, remoteRoot, rel, data))
				result.sent++;
			else
				result.errors++;
			continue;
		}
		if(localIt == local.end() && remoteIt != remote.end())
		{
			// local file missing (deleted or never on this device):
			// restore from the backup folder. This is not an overwrite,
			// so it needs no confirmation and is not gated by
			// allowLocalOverwrite.
			if(direction == BackupDirection::Backup)
			{
				// backup never deletes backup-folder-only files
				diagLog(std::format("runBackup decision remote-only keep {}", rel));
				continue;
			}
			diagLog(std::format("runBackup decision remote-only receive {}", rel));
			if(dryRun)
				continue;
			// screenshots received into the screenshot folder, everything else
			// into the save folder, mirroring the local layout
			auto [localRoot, localRel] = localTargetFor(rel);
			std::vector<uint8_t> data;
			if(readFile(ctx, remoteIt->second.uri, data) &&
				writeFile(ctx, localRoot, localRel, data))
				result.received++;
			else
				result.errors++;
			continue;
		}
		// both sides exist (per the listings)
		std::vector<uint8_t> localData, remoteData;
		bool localRead = readFile(ctx, localIt->second.uri, localData);
		bool remoteRead = readFile(ctx, remoteIt->second.uri, remoteData);
		if(!localRead && remoteRead &&
			direction == BackupDirection::Restore)
		{
			// Listed locally but unreadable (e.g. deleted after the
			// listing, or a stale provider listing): treat as
			// missing and restore it instead of erroring out.
			diagLog(std::format(
				"runBackup decision local-unreadable receive {}", rel));
			if(dryRun)
				continue;
			auto [localRoot, localRel] = localTargetFor(rel);
			if(writeFile(ctx, localRoot, localRel, remoteData))
				result.received++;
			else
				result.errors++;
			continue;
		}
		if(!remoteRead && localRead &&
			direction == BackupDirection::Backup)
		{
			diagLog(std::format(
				"runBackup decision remote-unreadable send {}", rel));
			if(dryRun)
				continue;
			if(writeFile(ctx, remoteRoot, rel, localData))
				result.sent++;
			else
				result.errors++;
			continue;
		}
		if(!localRead || !remoteRead)
		{
			result.errors++;
			continue;
		}
		if(localData.size() == remoteData.size() &&
			hashBuffer(localData) == hashBuffer(remoteData))
		{
			// Identical contents (size + hash, both sides read
			// successfully above). Skip the copy only when the
			// destination entry is verified: found by name in a
			// listing of a folder verified in its parent listing,
			// chained to the selected backup folder (Backup) or
			// the local save folder (Restore). Copying everything
			// every time made Auto Backup of a game with 10 states
			// take ~30s against Drive, but an unverified skip is
			// what once reported "all skipped" against an empty
			// visible folder (duplicate/trashed folder URI), so
			// anything unverified is always copied.
			bool destVerified = direction == BackupDirection::Restore
				? localIt->second.verified
				: remoteIt->second.verified;
			if(destVerified)
			{
				diagLog(std::format(
					"runBackup decision identical skip verified {} {} bytes",
					rel, localData.size()));
				result.skipped++;
				continue;
			}
			diagLog(std::format(
				"runBackup decision identical {}-copy unverified {} {} bytes",
				direction == BackupDirection::Restore ? "restore" : "backup",
				rel, localData.size()));
			if(dryRun)
				continue;
			if(direction == BackupDirection::Restore)
			{
				auto [localRoot, localRel] = localTargetFor(rel);
				if(writeFile(ctx, localRoot, localRel, remoteData))
					result.received++;
				else
					result.errors++;
			}
			else
			{
				if(writeFile(ctx, remoteRoot, rel, localData))
					result.sent++;
				else
					result.errors++;
			}
			continue;
		}
		diagLog(std::format("runBackup decision conflict {} local:{} remote:{}",
			rel, localData.size(), remoteData.size()));
		// Both sides exist and differ. Backup/Restore are one-way:
		// the source side always wins, no timestamp comparison.
		// The overwritten copy is kept as a timestamped .bak.
		if(dryRun)
		{
			if(direction == BackupDirection::Restore)
				result.localOverwrites.push_back(rel);
			continue;
		}
		auto suffix = backupSuffix(ctx);
		if(direction == BackupDirection::Backup)
		{
			// an empty remote copy (e.g. a lost cloud write) is not
			// worth keeping as a .bak; it only adds junk duplicates
			if(remoteData.size())
				writeFile(ctx, remoteRoot, rel + suffix, remoteData);
			if(writeFile(ctx, remoteRoot, rel, localData))
				result.sent++;
			else
				result.errors++;
		}
		else if(!allowLocalOverwrite)
		{
			// user did not confirm overwriting local files:
			// leave untouched
			result.declined++;
		}
		else
		{
			auto [localRoot, localRel] = localTargetFor(rel);
			writeFile(ctx, localRoot, localRel + suffix, localData);
			if(writeFile(ctx, localRoot, localRel, remoteData))
				result.received++;
			else
				result.errors++;
		}
	}
	log.info("backup done: sent:{} received:{} skipped:{} declined:{} errors:{}",
		result.sent, result.received, result.skipped,
		result.declined, result.errors);
	diagLog(std::format("runBackup end sent:{} received:{} skipped:{} declined:{} errors:{}",
		result.sent, result.received, result.skipped,
		result.declined, result.errors));
	return result;
}

// Game names found under a root: subfolder names, plus (for the save
// root) root-level save/state files with their extension stripped
std::set<std::string> collectGameNames(ApplicationContext ctx,
	const std::string &root, const std::string &stateExt, bool rootFiles)
{
	std::set<std::string> games;
	if(root.empty())
		return games;
	struct State
	{
		std::set<std::string> *games;
		const std::string *stateExt;
		bool rootFiles;
	} state{&games, &stateExt, rootFiles};
	try
	{
		ctx.forEachInDirectoryUri(root.c_str(),
			[&state](const FS::directory_entry &e)
			{
				std::string name{e.name()};
				if(name.empty() || name.starts_with('.') ||
					isBackupName(name))
					return true;
				if(e.type() == FS::file_type::directory)
				{
					state.games->insert(name);
				}
				else if(state.rootFiles &&
					e.type() == FS::file_type::regular)
				{
					// strip the save/state suffix (slot-aware, see
					// backupGameNameForRootFile) to get the game name;
					// a game with only manual states must still be
					// discovered here
					if(auto game = backupGameNameForRootFile(name,
						*state.stateExt); game.size())
						state.games->insert(std::move(game));
				}
				return true;
			}, {.test = true});
	}
	catch(std::exception &err)
	{
		log.error("error listing {}:{}", root, err.what());
		diagLog(std::format("collectGameNames exception {}: {}",
			root, err.what()));
	}
	return games;
}

// All-games backup: every game found locally (save/screenshot roots) or
// in the backup folder. One game's failure is counted and does not stop
// the rest; only an inaccessible backup folder is fatal.
BackupFolderResult runBackupAll(const BackupFolderJob &job, bool dryRun,
	bool allowLocalOverwrite, BackupDirection direction)
{
	BackupFolderResult result;
	auto ctx = job.ctx;
	diagLogPath = job.logPath;
	diagLog(std::format("runBackupAll begin dryRun:{} allowLocalOverwrite:{} direction:{}",
		dryRun, allowLocalOverwrite, int(direction)));
	if(job.backupFolderPath.empty())
	{
		result.error = "No backup folder selected";
		return result;
	}
	if(job.saveRoot.empty())
	{
		result.error = "No save folder";
		return result;
	}
	bool backupFolderListable = probeDirListable(ctx, job.backupFolderPath,
		"backup-folder");
	auto systemResolved = resolveChildDirEx(ctx, job.backupFolderPath,
		job.shortSystemName, !dryRun && direction != BackupDirection::Restore);
	auto &systemDir = systemResolved.uri;
	// Restore creates nothing in the backup folder: a missing
	// system folder there just means there is no backup yet, as
	// long as the selected folder itself can be listed.
	if(systemDir.empty() && !backupFolderListable)
	{
		result.error = "Backup folder is not accessible";
		result.backupFolderInaccessible = true;
		return result;
	}
	if(systemDir.empty() && !dryRun &&
		direction != BackupDirection::Restore)
	{
		result.error = "Backup folder is not accessible";
		result.backupFolderInaccessible = true;
		return result;
	}
	auto games = collectGameNames(ctx, job.saveRoot, job.stateExt, true);
	for(auto &name : collectGameNames(ctx, job.screenshotRoot,
		job.stateExt, false))
		games.insert(name);
	if(systemDir.size())
	{
		for(auto &name : collectGameNames(ctx, systemDir,
			job.stateExt, false))
			games.insert(name);
	}
	// Also take game names from the persisted remote-root cache.
	// If every local file of a game was deleted and the backup-folder
	// listing misses its folder (cloud listing lag, or a duplicate
	// empty system folder being resolved first), the game would
	// otherwise never be processed and its backup-folder copies could
	// not be restored. The cached root is verified by listing in
	// runBackupOne before use.
	{
		size_t linePos = 0;
		auto prefix = job.backupFolderPath + "\t" + job.shortSystemName + "\t";
		while(linePos < job.remoteRootCache.size())
		{
			auto lineEnd = job.remoteRootCache.find('\n', linePos);
			auto line = std::string_view{job.remoteRootCache}.substr(linePos,
				lineEnd == std::string_view::npos ? lineEnd
					: lineEnd - linePos);
			if(line.starts_with(prefix))
			{
				auto rest = line.substr(prefix.size());
				if(auto tab = rest.find('\t'); tab != std::string_view::npos
					&& tab > 0)
					games.insert(std::string{rest.substr(0, tab)});
			}
			if(lineEnd == std::string::npos)
				break;
			linePos = lineEnd + 1;
		}
	}
	diagLog(std::format("runBackupAll {} games", games.size()));
	int done = 0;
	for(auto &contentName : games)
	{
		if(job.progress)
			job.progress(done, int(games.size()), contentName);
		auto subJob = job;
		subJob.contentName = contentName;
		subJob.progress = {};
		BackupFolderResult sub;
		try
		{
			sub = runBackupOne(subJob, dryRun, allowLocalOverwrite,
				direction, systemResolved);
		}
		catch(std::exception &err)
		{
			diagLog(std::format("runBackupAll game {} exception: {}",
				contentName, err.what()));
			sub.errors++;
		}
		done++;
		result.games++;
		result.sent += sub.sent;
		result.received += sub.received;
		result.skipped += sub.skipped;
		result.declined += sub.declined;
		result.errors += sub.errors;
		for(auto &rel : sub.localOverwrites)
			result.localOverwrites.push_back(contentName + "/" + rel);
		for(auto &root : sub.resolvedRemoteRoots)
			result.resolvedRemoteRoots.push_back(root);
		if(sub.error.size())
		{
			diagLog(std::format("runBackupAll game {} error: {}",
				contentName, sub.error));
			result.errors++;
			if(sub.backupFolderInaccessible)
			{
				result.error = sub.error;
				result.backupFolderInaccessible = true;
				break;
			}
		}
	}
	if(job.progress)
		job.progress(done, int(games.size()), {});
	diagLog(std::format("runBackupAll end games:{} sent:{} received:{} skipped:{} declined:{} errors:{}",
		result.games, result.sent, result.received,
		result.skipped, result.declined, result.errors));
	return result;
}

BackupFolderResult runBackup(const BackupFolderJob &job, bool dryRun,
	bool allowLocalOverwrite, BackupDirection direction)
{
	return job.contentName.empty()
		? runBackupAll(job, dryRun, allowLocalOverwrite, direction)
		: runBackupOne(job, dryRun, allowLocalOverwrite, direction);
}

// Serialize backup runs so overlapping manual backups cannot touch the
// same files at once.
std::mutex backupMutex;

BackupFolderResult runBackupGuarded(const BackupFolderJob &job, bool dryRun,
	bool allowLocalOverwrite, BackupDirection direction)
{
	std::lock_guard lock{backupMutex};
	try
	{
		return runBackup(job, dryRun, allowLocalOverwrite, direction);
	}
	catch(std::exception &err)
	{
		// last line of defense: nothing may escape the worker thread
		log.error("backup failed with exception:{}", err.what());
		BackupFolderResult result;
		result.error = err.what();
		return result;
	}
	catch(...)
	{
		log.error("backup failed with unknown exception");
		BackupFolderResult result;
		result.error = "Unknown backup error";
		return result;
	}
}

std::string backupResultMessage(const BackupFolderResult &result,
	BackupDirection direction)
{
	// User-facing result stays simple; counts go to the diagnostic log.
	if(direction == BackupDirection::Backup)
		return result.errors > 0 ? "Backup done with errors" : "Backup done";
	if(direction == BackupDirection::Restore)
	{
		std::string msg = result.errors > 0 ? "Restore done with errors" : "Restore done";
		if(result.declined > 0)
			msg += "\nSome local files were kept";
		return msg;
	}
	return {};
}

const char *backupModeVerb(BackupDirection direction)
{
	switch(direction)
	{
		case BackupDirection::Backup: return "Backing up";
		case BackupDirection::Restore: return "Restoring";
		default: return "Backing up";
	}
}

const char *backupModeNoun(BackupDirection direction)
{
	switch(direction)
	{
		case BackupDirection::Backup: return "Backup";
		case BackupDirection::Restore: return "Restore";
		default: return "Backup";
	}
}

} // namespace

BackupFolderResult planBackupFolderJob(const BackupFolderJob &job,
	BackupDirection direction)
{
	return runBackupGuarded(job, true, false, direction);
}

BackupFolderResult runBackupFolderJob(const BackupFolderJob &job,
	bool allowLocalOverwrite, BackupDirection direction)
{
	return runBackupGuarded(job, false, allowLocalOverwrite, direction);
}

// ---- EmuApp orchestration (main thread) ----

bool EmuApp::backupFolderConfigured() const
{
	return backupFolderPath.size();
}

std::optional<BackupFolderJob> EmuApp::captureBackupFolderJob(
	std::string_view contentName)
{
	if(!backupFolderConfigured())
		return {};
	BackupFolderJob job;
	job.ctx = appContext();
	job.backupFolderPath = backupFolderPath;
	job.shortSystemName = system().shortSystemName();
	// empty contentName: manual all-games backup/restore from
	// Options > File Paths > Backup. Set: Auto Backup of just the
	// closing game, captured before closeSystem() clears it.
	job.contentName = contentName;
	// Save root without a loaded game: the configured saves folder,
	// else the loaded game's save folder, else the last ROM folder
	// (the default "content folder" saves location), else the
	// fallback app saves folder.
	if(system().userSaveDirectory().size() &&
		system().userSaveDirectory() != optionSavePathDefaultToken)
		job.saveRoot = system().userSaveDirectory();
	else if(system().contentSaveDirectory().size())
		job.saveRoot = system().contentSaveDirectory();
	else if(contentSearchPath.size())
		job.saveRoot = contentSearchPath;
	else
		// create=true: before the content folder is ever set this
		// folder does not exist yet, and Restore must still work
		job.saveRoot = system().fallbackSaveDirectory(true);
	job.screenshotRoot = screenshotDirectory();
	if(job.screenshotRoot.empty())
		job.screenshotRoot = job.saveRoot;
	job.stateExt = system().stateFilenameExt();
	job.remoteRootCache = backupFolderRemoteRootCache;
	// diagnostic log in the app media folder (user-visible via file
	// picker / Files app); fall back to the support path
	try
	{
		auto locations = appContext().rootFileLocations();
		if(locations.size() && locations[0].root.path.size())
			job.logPath = std::string{locations[0].root.path} + "/BitNES-backup-log.txt";
		else
			job.logPath = std::string{appContext().supportPath()} + "/BitNES-backup-log.txt";
	}
	catch(std::exception &err)
	{
		log.error("error resolving backup log path:{}", err.what());
	}
	return job;
}

namespace
{

// Run a plan or backup job on a detached worker thread and deliver the
// result on the main thread. v3 ran backup on the main thread because
// v1/v2 crashed on device, but that made game launch wait on slow
// cloud listings. The suspected crash cause, JNI local references
// accumulating on a thread that never returns to Java, is now handled
// by explicit DeleteLocalRef in the Android SAF wrappers
// (imagine/src/base/android/Application.cc), and thread attach/detach
// is handled by imagine's pthread-key JNI env. The job is fully
// captured by value, runs are serialized by backupMutex, and all UI
// work (dialogs, toasts, cache persistence) happens in the
// main-thread completion.
void runBackupOnWorker(EmuApp *app, BackupFolderJob job, bool dryRun,
	bool allowLocalOverwrite, BackupDirection direction,
	std::function<void(const BackupFolderResult &)> onDone)
{
	struct State
	{
		EmuApp *app;
		BackupFolderJob job;
		bool dryRun;
		bool allowLocalOverwrite;
		BackupDirection direction;
		std::function<void(const BackupFolderResult &)> onDone;
		BackupFolderResult result;
	};
	auto state = std::make_shared<State>(State{app, std::move(job), dryRun,
		allowLocalOverwrite, direction, std::move(onDone), {}});
	app->backupFolderRunning++;
	std::thread{[state]
	{
		state->result = state->dryRun ? planBackupFolderJob(state->job, state->direction)
			: runBackupFolderJob(state->job, state->allowLocalOverwrite,
				state->direction);
		// shared_ptr capture is 16 bytes, fitting the delegate storage
		state->app->appContext().runOnMainThread([state](ApplicationContext)
		{
			state->app->backupFolderRunning--;
			state->app->backupFolderRemoteRootCache = mergeRemoteRootCache(
				state->app->backupFolderRemoteRootCache, state->job,
				state->result.resolvedRemoteRoots);
			if(state->onDone)
				state->onDone(state->result);
		});
	}}.detach();
}

} // namespace

void EmuApp::runBackupFolderJobAsync(BackupFolderJob job, bool allowLocalOverwrite,
	BackupDirection direction,
	std::function<void(const BackupFolderResult &)> onDone)
{
	runBackupOnWorker(this, std::move(job), false, allowLocalOverwrite,
		direction, std::move(onDone));
}

void EmuApp::reselectBackupFolder(const Input::Event &e, BackupDirection direction)
{
	// Same direct system-picker route as Options > File Paths > Backup
	// Folder: BaseActivity takes the persistable URI permission when
	// the folder is picked, so the new selection survives restarts.
	// No view is pushed underneath the picker.
	FilePicker::selectDirectory(attachParams(), e, backupFolderPath,
		[this, e, direction](CStringView path, std::string_view displayName)
		{
			log.info("re-selected backup folder:{}", path);
			backupFolderPath = path;
			backupFolderDisplayName = displayName;
			backupFolderRemoteRootCache.clear();
			startManualBackup(e, direction);
		});
}

namespace
{

// Persistent backup status banner. The plain toast expires after 3
// seconds and progress only updated when a game started, so during a
// slow cloud listing/transfer (one game easily takes longer than 3s)
// the banner vanished mid-backup and it looked finished or stuck. Now
// the status is posted with a effectively-unlimited duration and
// replaced in place at every phase change (checking -> per-game ->
// backuping -> result), plus a heartbeat re-posts it with elapsed time
// every 2 seconds so a long single game still visibly progresses.
// The heartbeat only kicks in after 2s, so a fast backup just shows
// checking -> result without flicker. Every terminal path finishes
// the status and posts the result/error for 8 seconds; dialogs pause
// (hide) it and the run phase resumes it.
constexpr int backupStatusSecs = 3600;
constexpr int backupResultSecs = 8;

struct BackupStatusState
{
	std::mutex mutex;
	std::string base;
	std::atomic<bool> active{false};
	std::atomic<int> generation{0};
	int heartbeatGen = 0;
	EmuApp *app = nullptr;
	std::chrono::steady_clock::time_point start;
};

std::shared_ptr<BackupStatusState> backupStatus;
std::atomic<int> backupPhase{0}; // 0 = checking (plan), 1 = backuping

std::string backupStatusText(const std::shared_ptr<BackupStatusState> &state)
{
	std::lock_guard lock{state->mutex};
	auto secs = std::chrono::duration_cast<std::chrono::seconds>(
		std::chrono::steady_clock::now() - state->start).count();
	if(secs < 2)
		return state->base;
	return std::format("{} ({}s)", state->base, secs);
}

void postBackupStatus(EmuApp *app, const std::shared_ptr<BackupStatusState> &state)
{
	app->postMessage(backupStatusSecs, false, backupStatusText(state));
}

void spawnBackupHeartbeat(EmuApp *app,
	const std::shared_ptr<BackupStatusState> &state)
{
	int gen = ++state->generation;
	state->heartbeatGen = gen;
	state->app = app;
	std::thread{[app, state, gen]
	{
		while(state->active && state->generation == gen)
		{
			std::this_thread::sleep_for(std::chrono::seconds(1));
			if(!state->active || state->generation != gen)
				break;
			// delegate storage fits one shared_ptr capture only
			app->appContext().runOnMainThread([state](ApplicationContext)
			{
				if(state->active && state->generation == state->heartbeatGen)
					postBackupStatus(state->app, state);
			});
		}
	}}.detach();
}

void beginBackupStatus(EmuApp *app, std::string text)
{
	backupPhase = 0;
	backupStatus = std::make_shared<BackupStatusState>();
	backupStatus->base = std::move(text);
	backupStatus->start = std::chrono::steady_clock::now();
	backupStatus->active = true;
	postBackupStatus(app, backupStatus);
	spawnBackupHeartbeat(app, backupStatus);
}

void updateBackupStatus(EmuApp *app, std::string text)
{
	if(!backupStatus)
	{
		beginBackupStatus(app, std::move(text));
		return;
	}
	{
		std::lock_guard lock{backupStatus->mutex};
		backupStatus->base = std::move(text);
	}
	if(backupStatus->active)
		postBackupStatus(app, backupStatus);
}

void pauseBackupStatus(EmuApp *app)
{
	if(backupStatus)
		backupStatus->active = false;
	app->unpostMessage();
}

void resumeBackupStatus(EmuApp *app, std::string text)
{
	backupPhase = 1;
	if(!backupStatus)
	{
		beginBackupStatus(app, std::move(text));
		backupPhase = 1;
		return;
	}
	{
		std::lock_guard lock{backupStatus->mutex};
		backupStatus->base = std::move(text);
	}
	backupStatus->active = true;
	postBackupStatus(app, backupStatus);
	spawnBackupHeartbeat(app, backupStatus);
}

void finishBackupStatus()
{
	if(backupStatus)
		backupStatus->active = false;
	backupStatus.reset();
}

} // namespace

void EmuApp::confirmAndRunBackupFolderJob(BackupFolderJob job, const Input::Event &e,
	std::function<void(const BackupFolderResult &)> onDone, bool offerReselect,
	BackupDirection direction)
{
	// Plan on the worker thread first; local overwrites always need
	// the user's confirmation with the affected file list, including
	// The dialog is shown from the main-thread completion, so manual
	// backup never blocks the UI on cloud listings.
	struct State
	{
		EmuApp *app;
		BackupFolderJob job;
		Input::Event event;
		std::function<void(const BackupFolderResult &)> onDone;
		bool offerReselect;
		BackupDirection direction;
		// kept in State so the Yes/No delegates capture only the
		// shared_ptr (16 bytes, the delegate storage limit)
		std::function<void(bool)> run;
	};
	auto state = std::make_shared<State>(
		State{this, job, e, std::move(onDone), offerReselect, direction, {}});
	runBackupOnWorker(this, job, true, false, direction,
		[state](const BackupFolderResult &plan)
		{
			auto *app = state->app;
			if(plan.error.size())
			{
				finishBackupStatus();
				if(plan.backupFolderInaccessible && state->offerReselect)
				{
					// manual backup: guide the user to pick the folder
					// again instead of leaving them with a dead-end
					// error toast
					app->unpostMessage();
					app->pushAndShowModalView(
						std::make_unique<YesNoAlertView>(
							app->attachParams(),
							"The backup folder is not accessible.\n"
							"Access may have been revoked, or the folder moved.\n"
							"Select the backup folder again?",
							YesNoAlertView::Delegates
							{
								.onYes = [state](const Input::Event &e)
								{
									state->app->reselectBackupFolder(e,
										state->direction);
								}
							}), state->event);
				}
				else if(plan.backupFolderInaccessible)
				{
					app->postErrorMessage(backupResultSecs,
						std::format("{} failed: backup folder is not accessible.\n"
						"Select it again in Options > File Paths > Backup Folder",
						backupModeNoun(state->direction)));
				}
				else
				{
					app->postErrorMessage(backupResultSecs,
						std::format("{} failed: {}",
							backupModeNoun(state->direction), plan.error));
				}
				if(state->onDone)
					state->onDone(plan);
				return;
			}
			state->run = [state](bool allowLocalOverwrite)
			{
				resumeBackupStatus(state->app, std::format("{}...",
					backupModeVerb(state->direction)));
				state->app->runBackupFolderJobAsync(state->job,
					allowLocalOverwrite, state->direction,
					[state](const BackupFolderResult &result)
					{
						if(result.error.size())
							{
								finishBackupStatus();
							state->app->postErrorMessage(backupResultSecs,
								std::format("{} failed: {}",
									backupModeNoun(state->direction),
									result.error));
						}
						if(state->onDone)
							state->onDone(result);
					});
			};
			if(plan.localOverwrites.empty())
			{
				state->run(false);
				return;
			}
			std::string label = state->direction == BackupDirection::Restore
				? "Restore will overwrite these local files\n"
					"with the backup copies. Continue?\n"
				: "The backup folder has newer copies.\n"
					"Overwrite these local files?\n";
			size_t shown = std::min<size_t>(plan.localOverwrites.size(), 8);
			for(size_t i = 0; i < shown; i++)
				label += "\n" + plan.localOverwrites[i];
			if(plan.localOverwrites.size() > shown)
				label += std::format("\n...and {} more",
					plan.localOverwrites.size() - shown);
			pauseBackupStatus(app);
			app->pushAndShowModalView(std::make_unique<YesNoAlertView>(
				app->attachParams(), label,
				YesNoAlertView::Delegates
				{
					.onYes = [state](const Input::Event &) { state->run(true); },
					// declined: for Restore the whole restore is
					// cancelled (missing files are not restored
					// either, so "No" means nothing changes);
					// other modes continue send-only
					.onNo = [state](const Input::Event &)
					{
						if(state->direction == BackupDirection::Restore)
						{
							finishBackupStatus();
							state->app->postMessage(backupResultSecs, false,
								"Restore cancelled");
							if(state->onDone)
								state->onDone({});
						}
						else
							state->run(false);
					}
				}), state->event);
		});
}

void EmuApp::startManualBackup(const Input::Event &e,
	BackupDirection direction)
{
	if(!backupFolderConfigured())
	{
		postErrorMessage("Select a backup folder first");
		return;
	}
	auto job = captureBackupFolderJob();
	if(!job)
	{
		postErrorMessage("Select a backup folder first");
		return;
	}
	if(backupFolderRunning > 0)
	{
		// the persistent status banner already shows the running
		// backup; a short toast here would replace it and then expire,
		// leaving no status until the next game starts
		return;
	}
	// Flush the running game's battery save before comparing files,
	// but only when the save file still exists on disk. Flushing
	// unconditionally resurrects a save the user deleted externally
	// (e.g. to test restoring it from the backup folder): the recreated
	// file is identical to the backup-folder copy, so the restore never
	// happens and the result reads "all skipped". A missing local
	// file is exactly the case backup must receive, not overwrite from
	// memory. When the file exists, flushing keeps the sent copy
	// current with in-game saves made since the last suspend.
	if(direction != BackupDirection::Restore &&
		system().hasContent() && system().backupMemoryExists(*this))
		system().flushBackupMemory(*this);
	beginBackupStatus(this, "Checking backup folder...");
	// progress updates from the worker thread, delivered on the main
	// thread; all-games backup against a cloud folder can take a while
	struct ProgressState
	{
		EmuApp *app;
		int done;
		int total;
		std::string game;
		BackupDirection direction;
	};
	job->progress = [this, direction](int done, int total, const std::string &game)
	{
		auto state = std::make_shared<ProgressState>(
			ProgressState{this, done, total, game, direction});
		appContext().runOnMainThread([state](ApplicationContext)
		{
			if(state->game.size())
				updateBackupStatus(state->app, std::format(
					"{}: {}",
					backupPhase ? backupModeVerb(state->direction)
						: "Checking",
					state->game));
		});
	};
	confirmAndRunBackupFolderJob(*job, e,
		[this, direction](const BackupFolderResult &result)
		{
			if(!result.error.size() && result.games > 0)
			{
				finishBackupStatus();
				// after a restore, reload the running game's
				// battery save so closing the game does not flush
				// the pre-restore in-memory copy over the restored
				// file
				if(direction == BackupDirection::Restore &&
					system().hasContent())
					system().loadBackupMemory(*this);
				postMessage(backupResultSecs, result.errors > 0,
					backupResultMessage(result, direction));
			}
		}, true, direction);
}

void EmuApp::autoBackupOnContentClose(std::string_view nextContentPath)
{
	// Pro-only, opt-in, and silent when not set up: no backup folder
	// selected means nothing happens and no error is shown.
	if(!autoBackup || !isProAppPackage() || !backupFolderConfigured() ||
		!system().hasContent())
		return;
	// Reopening the same game: skip, so the copy cannot race the
	// new session's writes to the same save/state files (and the
	// game is still loaded, so nothing is being left behind).
	if(nextContentPath.size() &&
		nextContentPath == std::string_view{system().contentLocation()})
		return;
	auto job = captureBackupFolderJob(system().contentName());
	if(!job)
		return;
	// Defer to the next main-thread turn: the caller runs
	// closeSystem() right after this, which flushes the battery
	// save and writes the autosave state, and the copy must include
	// those final writes. The copy itself runs on the worker
	// thread, so even a slow cloud folder (Drive listings can take
	// seconds) never blocks the close/switch transition; feedback
	// is the same persistent status banner as manual backup (with
	// elapsed seconds), switching to a short completion message,
	// plus an error toast on failure. A short start toast read as
	// "done" the moment it expired, so it must not disappear
	// before the copy actually finishes.
	// Rapid switching enqueues into pendingAutoBackups instead of
	// spawning a worker thread per switch (they would pile up on
	// backupMutex in no guaranteed order, and each completion
	// toast would fight over the shared status banner): one job
	// runs at a time, a repeat of a still-pending game replaces
	// its job with the latest capture, and the banner is owned by
	// the batch as a whole. The currently running job is never
	// replaced; if the same game is closed again while its backup
	// is running, a fresh job queues behind it.
	// If the app is killed before the worker finishes, that one
	// auto backup is simply lost; the previous backup stays.
	struct State
	{
		EmuApp *app;
		BackupFolderJob job;
	};
	auto state = std::make_shared<State>(State{this, std::move(*job)});
	appContext().runOnMainThread([state](ApplicationContext)
	{
		auto *app = state->app;
		for(auto &pending : app->pendingAutoBackups)
		{
			if(pending.contentName == state->job.contentName)
			{
				pending = std::move(state->job);
				return;
			}
		}
		app->pendingAutoBackups.push_back(std::move(state->job));
		app->pumpAutoBackupQueue();
	});
}

void EmuApp::pumpAutoBackupQueue()
{
	if(autoBackupActive || pendingAutoBackups.empty())
		return;
	autoBackupActive = true;
	auto job = std::move(pendingAutoBackups.front());
	pendingAutoBackups.erase(pendingAutoBackups.begin());
	// if a manual backup is already running its banner owns the
	// shared status; don't replace or finish it here. Ownership is
	// decided once per batch and kept until the queue drains.
	if(autoBackupBatchDone == 0 && !autoBackupBatchError)
		autoBackupOwnsStatus = backupFolderRunning == 0;
	if(autoBackupOwnsStatus)
	{
		if(autoBackupBatchDone == 0 && !autoBackupBatchError)
			beginBackupStatus(this,
				std::format("Auto backup: {}", job.contentName));
		else
			updateBackupStatus(this,
				std::format("Auto backup: {}", job.contentName));
	}
	runBackupFolderJobAsync(job, false, BackupDirection::Backup,
		[this, contentName = job.contentName](
			const BackupFolderResult &result)
		{
			if(result.error.size() || result.errors > 0)
				autoBackupBatchError = true;
			else
			{
				autoBackupBatchDone++;
				autoBackupBatchCopied += result.sent;
				autoBackupBatchSkipped += result.skipped;
				autoBackupLastDone = contentName;
			}
			autoBackupActive = false;
			if(!pendingAutoBackups.empty())
			{
				pumpAutoBackupQueue();
				return;
			}
			if(autoBackupOwnsStatus)
				finishBackupStatus();
			autoBackupOwnsStatus = false;
			if(autoBackupBatchError)
				postErrorMessage(4,
					"Auto backup failed. Check the backup folder in Options > File Paths > Backup");
			else if(autoBackupBatchDone > 1)
				postMessage(4, false, "Auto backup done");
			else if(autoBackupBatchDone == 1)
				postMessage(4, false, std::format(
					"Auto backup done: {}", autoBackupLastDone));
			autoBackupBatchError = false;
			autoBackupBatchDone = 0;
			autoBackupBatchCopied = 0;
			autoBackupBatchSkipped = 0;
			autoBackupLastDone.clear();
		});
}

}