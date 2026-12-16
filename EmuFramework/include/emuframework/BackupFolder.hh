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

#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/base/ApplicationContext.hh>
#endif
#ifndef IG_USE_MODULE_STD
#include <functional>
#include <string>
#include <utility>
#include <vector>
#endif

namespace EmuEx
{

class EmuApp;

// Manual backup/restore (Back Up Now / Restore) is available in both
// the free and Pro packages. Auto Backup (backing up the closing game
// on Close Content) is Pro-only, gated by isProAppPackage().

// Free/Pro share one binary per system, so Pro-only features key off
// the Android process name, which is the package name optionally
// followed by a ":process" suffix. Pro packages are named
// app.bit<system>pro.android, so the check is the "pro.android"
// suffix. Cached after the first read; a failed read counts as free
// so the gate fails closed. (Named differently from N64.emu's own
// isProPackage() to avoid a duplicate symbol when both link.)
bool isProAppPackage();
struct BackupFolderResult
{
	int sent{};      // local -> backup folder
	int received{};  // backup folder -> local
		int skipped{};   // identical content
	int declined{};  // local overwrites skipped (not confirmed / send-only)
	int errors{};
	std::string error; // fatal error message, empty on success
	// the backup folder itself could not be listed or created in; the UI
	// should offer re-selecting it (persistable URI permission may be
	// gone, e.g. the folder was moved or access was revoked)
	bool backupFolderInaccessible{};
	// relative paths of local files that would be overwritten by newer
	// backup-folder copies; filled by planBackupFolderJob()
	std::vector<std::string> localOverwrites;
	// real URIs of <backupFolder>/<shortSystemName>/<contentName> as
	// resolved by this run, per game; the caller persists them (see
	// BackupFolderJob::remoteRootCache) so the next run does not have to
	// find the folders by listing their parent, which cloud providers
	// may answer with a stale listing that lacks them
	std::vector<std::pair<std::string, std::string>> resolvedRemoteRoots;
	int games{}; // games processed (all-games backup)
};

enum class BackupDirection
{
	// Backup/restore: one-way copies with no
	// newer-wins conflict resolution. Backup always writes local
	// over the backup folder; Restore always writes the backup
	// folder over local (after the overwrite confirmation), and
	// restores files that are missing locally. Files present only
	// on the destination side are left alone, never deleted.
	Backup,
	Restore,
};

// Everything a backup run needs, captured on the main thread so the worker
// thread never touches EmuApp/EmuSystem state that the UI or emulation
// thread may mutate concurrently (content name, paths, options).
struct BackupFolderJob
{
	IG::ApplicationContext ctx;
	std::string backupFolderPath;
	std::string shortSystemName;
	// empty contentName means all games under the save/screenshot
	// roots (manual Back Up Now / Restore); a set contentName backs
	// up just that game (Auto Backup on Close Content)
	std::string contentName;
	std::string saveRoot;
	std::string screenshotRoot;
	std::string stateExt;
	// diagnostic log file (plain path in the app media folder); every backup
	// step is appended and flushed so a crash leaves the last step behind
	std::string logPath;
	// previously resolved remote-root URIs, one tab-separated entry
	// per line (backupFolderPath, shortSystemName, contentName, URI);
	// each is verified by listing before use and ignored (falling
	// back to name-based resolution) when it no longer works
	std::string remoteRootCache;
	// progress callback for all-games backup (games done, games total,
	// current game), called on the worker thread; must not touch UI
	// directly
	std::function<void(int, int, const std::string &)> progress;
};

// Dry run: reports which local files would be overwritten, writes nothing.
BackupFolderResult planBackupFolderJob(const BackupFolderJob &job,
	BackupDirection direction = BackupDirection::Backup);

// Synchronously syncs save/state/screenshot files with
// <backupFolder>/<shortSystemName>/<contentName>/... for the job's game,
// or for every game found locally or in the backup folder when
// contentName is empty. A failure in one game is counted in errors
// and does not stop the remaining games.
// Local files are only overwritten when allowLocalOverwrite is true (the
// user confirmed the list from planBackupFolderJob); otherwise those files
// are left untouched and counted in result.declined.
// Never throws: failures are reported in the result. Safe to call from a
// worker thread; does not touch UI. Concurrent calls are serialized.
BackupFolderResult runBackupFolderJob(const BackupFolderJob &job,
	bool allowLocalOverwrite, BackupDirection direction = BackupDirection::Backup);

}
